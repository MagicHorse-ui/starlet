#include "starlet/gx/gles/program_builder.hpp"
#include "starlet/gx/direct.hpp"
#include "starlet/gx/gles/program_list.hpp"

#include <GLES3/gl32.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <algorithm>
#include <set>
#include <type_traits>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace starlet::gx {
namespace {
// EGL 1.5 names and values; libEGL is the one SDL already loaded, found at run time.
using EGLDisplay = void*;
using EGLContext = void*;
using EGLSurface = void*;
using EGLConfig = void*;
using EGLint = std::int32_t;
using EGLBoolean = unsigned;
constexpr EGLint egl_config_id = 0x3028, egl_surface_type = 0x3033, egl_pbuffer_bit = 0x0001, egl_renderable_type = 0x3040,
                 egl_opengl_es3_bit = 0x0040, egl_none = 0x3038, egl_extensions = 0x3055, egl_height = 0x3056, egl_width = 0x3057,
                 egl_context_major_version = 0x3098, egl_context_minor_version = 0x30fb;
} // namespace

struct GlesProgramBuilder::Context {
    EGLDisplay (*current_display)() = nullptr;
    EGLContext (*current_context)() = nullptr;
    EGLBoolean (*query_context)(EGLDisplay, EGLContext, EGLint, EGLint*) = nullptr;
    EGLBoolean (*choose_config)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    EGLContext (*create_context)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLSurface (*create_pbuffer)(EGLDisplay, EGLConfig, const EGLint*) = nullptr;
    EGLBoolean (*make_current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLBoolean (*destroy_context)(EGLDisplay, EGLContext) = nullptr;
    EGLBoolean (*destroy_surface)(EGLDisplay, EGLSurface) = nullptr;
    const char* (*query_string)(EGLDisplay, EGLint) = nullptr;
    EGLDisplay display = nullptr;
    EGLContext context = nullptr;
    EGLSurface surface = nullptr;

    // A context sharing objects with the current one: surfaceless where offered, else on a small pbuffer.
    bool create() {
        void* library = nullptr;
        for (const char* name : {"libEGL.so.1", "libEGL.so"})
            if ((library = dlopen(name, RTLD_NOW | RTLD_NOLOAD)) != nullptr) break;
        if (!library) return false;
        auto load = [library](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
            return function != nullptr;
        };
        if (!load(current_display, "eglGetCurrentDisplay") || !load(current_context, "eglGetCurrentContext") ||
            !load(query_context, "eglQueryContext") || !load(choose_config, "eglChooseConfig") ||
            !load(create_context, "eglCreateContext") || !load(create_pbuffer, "eglCreatePbufferSurface") ||
            !load(make_current, "eglMakeCurrent") || !load(destroy_context, "eglDestroyContext") ||
            !load(destroy_surface, "eglDestroySurface") || !load(query_string, "eglQueryString"))
            return false;
        display = current_display();
        const auto shared = current_context();
        if (!display || !shared) return false;
        const char* extensions = query_string(display, egl_extensions);
        const bool surfaceless = extensions && std::strstr(extensions, "EGL_KHR_surfaceless_context");
        EGLint id = 0, count = 0;
        EGLConfig config = nullptr;
        query_context(display, shared, egl_config_id, &id);
        const EGLint same[] = {egl_config_id, id, egl_none};
        const EGLint pbuffer[] = {egl_surface_type, egl_pbuffer_bit, egl_renderable_type, egl_opengl_es3_bit, egl_none};
        if (!choose_config(display, surfaceless ? same : pbuffer, &config, 1, &count) || count != 1) return false;
        const EGLint version[] = {egl_context_major_version, 3, egl_context_minor_version, 1, egl_none};
        context = create_context(display, config, shared, version);
        if (!context) return false;
        if (!surfaceless) {
            const EGLint size[] = {egl_width, 16, egl_height, 16, egl_none};
            if (!(surface = create_pbuffer(display, config, size))) return false;
        }
        return true;
    }
    ~Context() {
        if (surface) destroy_surface(display, surface);
        if (context) destroy_context(display, context);
    }
};

namespace {
std::uint64_t source_key(const std::string& vertex, const std::string& fragment) {
    std::uint64_t h = 14695981039346656037ull;
    for (const auto* text : {&vertex, &fragment})
        for (unsigned char ch : *text) { h ^= ch; h *= 1099511628211ull; }
    return h ^ (vertex.size() << 32);
}
// The card serves waiting requests together, so several readers wait less behind the game's disc reads.
constexpr unsigned read_threads = 4;
void lower_priority() {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#endif
}
} // namespace

GlesProgramBuilder::GlesProgramBuilder(GlesProgramCache& cache, std::vector<std::string> lists, FramebufferFetch fetch, unsigned workers,
                                       GlesProgramBuilderPolicy policy, GlesInternalPrograms internal)
    : cache_(cache), lists_(std::move(lists)), fetch_(fetch), policy_(policy), internal_(std::move(internal)), start_(std::chrono::steady_clock::now()) {
    if (!cache_.enabled()) return;
    for (unsigned i = 0; i < std::max(workers, 1u); ++i) {
        auto context = std::make_unique<Context>();
        if (!context->create()) break;
        contexts_.push_back(std::move(context));
    }
    if (contexts_.empty()) return;
    // The renderer needs its own few first, and the lists name only some of them.
    if (internal_.cache)
        for (const auto key : internal_.cache->keys()) reads_.emplace_back(internal_.cache, key);
    reading_ = read_threads;
    for (unsigned i = 0; i < contexts_.size(); ++i) threads_.emplace_back([this, i] { work(i); });
    for (unsigned i = 0; i < read_threads; ++i) readers_.emplace_back([this] { read_ahead(); });
}

GlesProgramBuilder::~GlesProgramBuilder() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    for (auto& thread : threads_) thread.join();
    for (auto& reader : readers_) reader.join();
}

void GlesProgramBuilder::background() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        background_ = true;
    }
    wake_.notify_all();
}

bool ProgramRequests::add(std::uint64_t key, std::string vertex, std::string fragment) {
    if (!pending_.insert(key).second) return false;
    queue_.push_back({key, std::move(vertex), std::move(fragment)});
    return true;
}

bool ProgramRequests::take(Request& request, bool newest_first) {
    if (queue_.empty()) return false;
    request = take_request(queue_, newest_first);
    return true;
}

bool ProgramRequests::claim(std::uint64_t key) {
    const auto it = std::find_if(queue_.begin(), queue_.end(), [key](const Request& r) { return r.key == key; });
    if (it == queue_.end()) return false;
    queue_.erase(it);
    pending_.erase(key);
    return true;
}

void GlesProgramBuilder::request(const std::string& vertex, const std::string& fragment) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_ || !requests_.add(source_key(vertex, fragment), vertex, fragment)) return;
    }
    wake_.notify_all();
}

bool GlesProgramBuilder::building(const std::string& vertex, const std::string& fragment) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_.pending(source_key(vertex, fragment));
}

bool GlesProgramBuilder::claim(const std::string& vertex, const std::string& fragment) {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_.claim(source_key(vertex, fragment));
}

GlesProgramBuilderStats GlesProgramBuilder::stats() const {
    GlesProgramBuilderStats s;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        s.queued = requests_.queued_count();
        s.pending = requests_.pending_count();
    }
    s.running = running();
    s.planned = planned_;
    s.to_build = s.planned ? todo_.size() : 0;
    s.finished = s.planned ? std::min<std::size_t>(finished_, todo_.size()) : 0;
    s.lists_done = s.planned && s.finished == s.to_build;
    s.listed = listed_; s.built = built_; s.internal_built = internal_built_; s.rejected = rejected_; s.failed = failed_; s.requested = requested_;
    return s;
}

void GlesProgramBuilder::build(GlesProgramCache& cache, const std::string& vertex, const std::string& fragment,
                               std::atomic<std::size_t>& count) {
    if (cache.contains(vertex, fragment)) return;
    try {
        glDeleteProgram(link_program(vertex, fragment, cache));
        ++count;
    } catch (const std::exception& e) {
        if (++failed_ <= 4) std::fprintf(stderr, "Shader build failed: %s\n", e.what());
    }
}

// Builds one requested program; false when none is waiting.
bool GlesProgramBuilder::serve_request() {
    ProgramRequests::Request job;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!requests_.take(job, policy_.newest_first)) return false;
    }
    build(cache_, job.vertex, job.fragment, requested_);
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.done(job.key);
    return true;
}

void GlesProgramBuilder::queue_read(std::uint64_t key) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reads_.emplace_back(&cache_, key);
    }
    wake_.notify_all();
}

void GlesProgramBuilder::read_ahead() {
    bool lowered = false;
    for (;;) {
        std::pair<GlesProgramCache*, std::uint64_t> next;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || planned_ || !reads_.empty(); });
            if (stop_ || reads_.empty()) break;
            next = reads_.front();
            reads_.pop_front();
        }
        if (background_ && !lowered) {
            lower_priority();
            lowered = true;
        }
        read_ += next.first->read_ahead(next.second);
    }
    if (--reading_ || !read_) return;
    std::printf("Shader cache: %zu read ahead, %.1f MB, %.1f s\n", read_.load(), cache_.kept_bytes() / 1e6,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count());
    std::fflush(stdout);
}

// Worker 0: the listed programs whose sources the cache lacks, planned again when built.
void GlesProgramBuilder::plan() {
    std::set<std::vector<std::uint32_t>> seen;
    std::unordered_set<std::uint64_t> sources;
    for (const auto& list : lists_) {
        for (auto& words : read_program_list(list)) {
            if (stop_) return;
            if (!seen.insert(words).second) continue;
            ++listed_;
            if (words[0] == internal_program_word) {
                const auto internal = internal_.cache && internal_.cache->enabled() ? internal_.sources(words) : std::nullopt;
                if (!internal) ++rejected_;
                else if (!internal_.cache->contains(internal->vertex, internal->fragment))
                    todo_.push_back({std::move(words), false, false, true});
                continue;
            }
            // A batched variant with options ends with them after the batched word.
            std::uint32_t options = 0;
            if (words.size() == 103 && words[101] == batched_program_word && words[102] && !(words[102] & ~batched_options_mask)) {
                options = words.back();
                words.pop_back();
            }
            const bool batched = words.size() == 102 && words.back() == batched_program_word;
            const bool instanced = words.size() == 102 && words.back() == instanced_program_word;
            if (batched || instanced) words.pop_back();
            // The device's own fetch mode keys the programs its draws will ask for.
            words[0] = (words[0] & ~0xf0000u) | (static_cast<std::uint32_t>(fetch_) << 16);
            try {
                State state;
                VertexLayout layout;
                std::uint8_t latched = 0;
                DirectProgramResult planned;
                // Batched variants plan without the latch, as the renderer plans them.
                if (!direct_program_state(words, state, layout, &latched) ||
                    !(planned = plan_direct_program(state, layout, fetch_, DirectShading::fast, batched, batched ? 0 : latched,
                                                    instanced, options))) {
                    ++rejected_;
                    continue;
                }
                const auto& p = *planned.program;
                const auto key = cache_.key(p.vertex, p.fragment);
                if (!sources.insert(key).second) continue;
                if (cache_.contains(key)) queue_read(key);
                else todo_.push_back({std::move(words), batched, instanced, false, options});
            } catch (const std::exception&) {
                ++rejected_;
            }
        }
    }
}

void GlesProgramBuilder::work(unsigned index) {
    auto& c = *contexts_[index];
    const bool current = c.make_current(c.display, c.surface, c.surface, c.context);
    if (index == 0) {
        if (current) plan();
        if (current && todo_.empty() && !lists_.empty()) {
            std::printf("Shader prebuild: %zu listed, all cached (%.1f s)\n", listed_.load(),
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count());
            std::fflush(stdout);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            planned_ = true;
            // Without a current context nothing completes; the renderer links requests itself.
            if (!current) { stop_ = true; requests_.clear(); }
        }
        wake_.notify_all();
    } else {
        std::unique_lock<std::mutex> lock(mutex_);
        wake_.wait(lock, [this] { return planned_ || stop_; });
    }
    bool lowered = false;
    while (current && !stop_) {
        if (background_ && !lowered) {
            if (index >= std::max(policy_.request_workers, 1u)) break;
            if (!policy_.normal_priority) lower_priority();
            lowered = true;
        }
        if (serve_request()) continue;
        const auto at = next_++;
        if (at >= todo_.size()) break;
        if (todo_[at].internal) {
            if (const auto p = internal_.sources(todo_[at].words)) build(*internal_.cache, p->vertex, p->fragment, internal_built_);
        } else try {
            State state;
            VertexLayout layout;
            std::uint8_t latched = 0;
            DirectProgramResult planned;
            if (direct_program_state(todo_[at].words, state, layout, &latched) &&
                (planned = plan_direct_program(state, layout, fetch_, DirectShading::fast, todo_[at].batched,
                                               todo_[at].batched ? 0 : latched, todo_[at].instanced, todo_[at].options)))
                build(cache_, planned.program->vertex, planned.program->fragment, built_);
        } catch (const std::exception&) {
            ++failed_;
        }
        if (++finished_ == todo_.size() && !lists_.empty()) {
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
            std::printf("Shader prebuild: %zu listed, %zu built, %zu unusable, %zu failed, %.0f s\n", listed_.load(), built_ + internal_built_,
                        rejected_.load(), failed_.load(), seconds);
            std::fflush(stdout);
        }
    }
    // Request workers stay for the renderer's requests.
    if (index < std::max(policy_.request_workers, 1u) && current) {
        if (!lowered && !policy_.normal_priority) lower_priority();
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || requests_.queued(); });
                if (stop_) break;
            }
            while (!stop_ && serve_request()) {}
        }
        if (index == 0 && requested_) {
            std::printf("Shaders built during play: %zu\n", requested_.load());
            std::fflush(stdout);
        }
    }
    if (current) c.make_current(c.display, nullptr, nullptr, nullptr);
}

} // namespace starlet::gx
