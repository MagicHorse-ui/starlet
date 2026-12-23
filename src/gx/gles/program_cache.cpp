#include "starlet/gx/gles/program_cache.hpp"

#include <GLES3/gl32.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace starlet::gx {
namespace {
constexpr char magic[8] = {'G', 'X', 'P', 'R', 'O', 'G', '0', '1'};
constexpr std::uint64_t fnv_basis = 14695981039346656037ull;

thread_local ProgramWork work;
struct Timed {
    double& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~Timed() { total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};

std::uint64_t fnv(std::uint64_t h, const void* data, std::size_t size) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}
std::uint64_t entry_key(std::string_view identity, std::string_view vertex, std::string_view fragment) {
    constexpr char end = 0;
    auto h = fnv(fnv(fnv_basis, identity.data(), identity.size()), &end, 1);
    h = fnv(fnv(h, vertex.data(), vertex.size()), &end, 1);
    return fnv(h, fragment.data(), fragment.size());
}
std::uint64_t source_check(std::string_view vertex, std::string_view fragment) {
    auto h = std::uint64_t(vertex.size()) << 32 | fragment.size();
    for (const auto text : {vertex, fragment})
        for (unsigned char ch : text) { h = (h ^ ch) * 0x9e3779b97f4a7c15ull; h ^= h >> 32; }
    return h;
}
std::string gl_string(GLenum name) {
    const auto* s = glGetString(name);
    return s ? reinterpret_cast<const char*>(s) : "";
}
void pending_error(const char* operation) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR) throw std::runtime_error(std::string(operation) + ": GLES error " + std::to_string(error));
}
void put32(std::vector<unsigned char>& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<unsigned char>(value >> (8 * i)));
}
void put(std::vector<unsigned char>& out, const std::string& text) {
    put32(out, static_cast<std::uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
}
struct Reader {
    const std::vector<unsigned char>& data;
    std::size_t at = 0;
    bool u32(std::uint32_t& value) {
        if (data.size() - at < 4) return false;
        value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= std::uint32_t(data[at + i]) << (8 * i);
        at += 4;
        return true;
    }
    bool span(std::size_t size, const unsigned char*& out) {
        if (data.size() - at < size) return false;
        out = data.data() + at;
        at += size;
        return true;
    }
    bool text(std::string_view& out) {
        std::uint32_t size = 0;
        const unsigned char* bytes = nullptr;
        if (!u32(size) || !span(size, bytes)) return false;
        out = {reinterpret_cast<const char*>(bytes), size};
        return true;
    }
};
bool read_file(const std::string& path, std::vector<unsigned char>& out) {
    Timed timed{work.read_ms};
    auto* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    bool ok = !std::fseek(file, 0, SEEK_END);
    const long size = ok ? std::ftell(file) : -1;
    ok = size >= 0 && !std::fseek(file, 0, SEEK_SET);
    if (ok) {
        out.resize(static_cast<std::size_t>(size));
        ok = std::fread(out.data(), 1, out.size(), file) == out.size();
    }
    std::fclose(file);
    return ok;
}
bool write_file(const std::string& path, const std::vector<unsigned char>& data) {
    const auto temporary = path + ".tmp";
    auto* file = std::fopen(temporary.c_str(), "wb");
    if (!file) return false;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    if (!std::fclose(file) && written && !std::rename(temporary.c_str(), path.c_str())) return true;
    std::remove(temporary.c_str());
    return false;
}
// Entries are named by 16 lowercase hex digits and ".bin", with ".tmp" appended while written.
bool entry_name(const char* name, bool& temporary) {
    for (unsigned i = 0; i < 16; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    if (std::strncmp(name + 16, ".bin", 4)) return false;
    temporary = !std::strcmp(name + 20, ".tmp");
    return temporary || name[20] == '\0';
}
} // namespace

GlesProgramCache::GlesProgramCache(std::string directory) : directory_(std::move(directory)) {
    if (directory_.empty()) return;
    GLint formats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    if (formats <= 0) return;
    identity_ = gl_string(GL_VENDOR) + '\n' + gl_string(GL_RENDERER) + '\n' + gl_string(GL_VERSION) + '\n' +
                gl_string(GL_SHADING_LANGUAGE_VERSION);
    if (::mkdir(directory_.c_str(), 0755) && errno != EEXIST) return;
    auto* dir = ::opendir(directory_.c_str());
    if (!dir) return;
    std::vector<std::uint64_t> entries;
    std::vector<std::string> temporaries;
    while (const auto* e = ::readdir(dir)) {
        bool temporary = false;
        if (!entry_name(e->d_name, temporary)) continue;
        if (temporary) temporaries.push_back(directory_ + '/' + e->d_name);
        else entries.push_back(std::strtoull(e->d_name, nullptr, 16));
    }
    ::closedir(dir);
    for (const auto& name : temporaries) std::remove(name.c_str());
    // Entries of older shader generators or drivers never match again; they are the
    // oldest, and anything removed by mistake is rebuilt on its next use.
    if (entries.size() > max_entries) {
        std::vector<std::pair<long long, std::uint64_t>> ages;
        for (const auto entry : entries) {
            struct stat s{};
            ages.emplace_back(::stat(path(entry).c_str(), &s) ? 0 : static_cast<long long>(s.st_mtime), entry);
        }
        std::sort(ages.begin(), ages.end());
        const auto removed = entries.size() - max_entries * 3 / 4;
        entries.clear();
        for (std::size_t i = 0; i < ages.size(); ++i) {
            if (i < removed) std::remove(path(ages[i].second).c_str());
            else entries.push_back(ages[i].second);
        }
    }
    entries_.insert(entries.begin(), entries.end());
    enabled_ = true;
}

std::string GlesProgramCache::path(std::uint64_t key) const {
    char name[24];
    std::snprintf(name, sizeof name, "/%016llx.bin", static_cast<unsigned long long>(key));
    return directory_ + name;
}

std::uint64_t GlesProgramCache::key(const std::string& vertex, const std::string& fragment) const {
    return entry_key(identity_, vertex, fragment);
}

std::shared_ptr<const GlesProgramCache::Binary> GlesProgramCache::kept(std::uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = kept_.find(key);
    return it == kept_.end() ? nullptr : it->second;
}

void GlesProgramCache::keep(std::uint64_t key, std::shared_ptr<const Binary> binary) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto size = binary->bytes.size();
    if (kept_bytes_ + size > max_kept_bytes || !kept_.emplace(key, std::move(binary)).second) return;
    kept_bytes_ += size;
}

void GlesProgramCache::reject(std::uint64_t key) {
    ++rejected_;
    std::remove(path(key).c_str());
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(key);
    if (const auto it = kept_.find(key); it != kept_.end()) {
        kept_bytes_ -= it->second->bytes.size();
        kept_.erase(it);
    }
}

std::size_t GlesProgramCache::kept_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return kept_bytes_;
}

bool GlesProgramCache::contains(std::uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.count(key) != 0;
}

std::vector<std::uint64_t> GlesProgramCache::keys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {entries_.begin(), entries_.end()};
}

bool GlesProgramCache::contains(const std::string& vertex, const std::string& fragment) const {
    return enabled_ && contains(key(vertex, fragment));
}

std::shared_ptr<const GlesProgramCache::Binary> GlesProgramCache::read(std::uint64_t key) {
    std::vector<unsigned char> data;
    if (!contains(key) || !read_file(path(key), data)) {
        ++misses_;
        return nullptr;
    }
    // The trailing checksum covers everything before it, so a torn write is rejected
    // before the driver sees the binary.
    bool valid = data.size() > sizeof magic + 8 && !std::memcmp(data.data(), magic, sizeof magic);
    if (valid) {
        std::uint64_t sum = 0;
        for (unsigned i = 0; i < 8; ++i) sum |= std::uint64_t(data[data.size() - 8 + i]) << (8 * i);
        valid = sum == fnv(fnv_basis, data.data(), data.size() - 8);
    }
    Reader in{data, sizeof magic};
    std::string_view identity, vertex, fragment;
    std::uint32_t size = 0;
    const unsigned char* bytes = nullptr;
    auto binary = std::make_shared<Binary>();
    valid = valid && in.text(identity) && in.text(vertex) && in.text(fragment) && entry_key(identity, vertex, fragment) == key;
    if (valid && identity != identity_) {
        ++misses_;
        return nullptr;
    }
    valid = valid && in.u32(binary->format) && in.u32(size) && size && in.span(size, bytes) &&
            data.size() - in.at == 8;
    if (!valid) {
        reject(key);
        return nullptr;
    }
    binary->check = source_check(vertex, fragment);
    binary->bytes.assign(bytes, bytes + size);
    keep(key, binary);
    return binary;
}

bool GlesProgramCache::read_ahead(std::uint64_t key) {
    if (!enabled_ || kept_bytes() >= max_kept_bytes) return false;
    return kept(key) || read(key);
}

unsigned GlesProgramCache::load(const std::string& vertex, const std::string& fragment) {
    if (!enabled_) return 0;
    const auto id = key(vertex, fragment);
    auto binary = kept(id);
    if (!binary && !(binary = read(id))) return 0;
    if (binary->check != source_check(vertex, fragment)) {
        reject(id);
        return 0;
    }
    pending_error("program cache load");
    Timed timed{work.driver_ms};
    const auto program = glCreateProgram();
    if (!program) throw std::runtime_error("GLES program allocation failed");
    glProgramBinary(program, binary->format, binary->bytes.data(), static_cast<GLsizei>(binary->bytes.size()));
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (glGetError() != GL_NO_ERROR || !linked) {
        glDeleteProgram(program);
        reject(id);
        return 0;
    }
    ++hits_;
    ++work.loaded;
    return program;
}

void GlesProgramCache::prepare(unsigned program) const {
    if (enabled_) glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
}

void GlesProgramCache::store(unsigned program, const std::string& vertex, const std::string& fragment) {
    if (!enabled_) return;
    pending_error("program cache store");
    GLint size = 0;
    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &size);
    std::vector<unsigned char> binary(size > 0 ? static_cast<std::size_t>(size) : 0);
    GLsizei written = 0;
    GLenum format = 0;
    if (size > 0) glGetProgramBinary(program, size, &written, &format, binary.data());
    if (glGetError() != GL_NO_ERROR || written <= 0) {
        ++store_failures_;
        return;
    }
    std::vector<unsigned char> data(magic, magic + sizeof magic);
    put(data, identity_);
    put(data, vertex);
    put(data, fragment);
    put32(data, format);
    put32(data, static_cast<std::uint32_t>(written));
    data.insert(data.end(), binary.begin(), binary.begin() + written);
    const auto sum = fnv(fnv_basis, data.data(), data.size());
    for (unsigned i = 0; i < 8; ++i) data.push_back(static_cast<unsigned char>(sum >> (8 * i)));
    const auto id = key(vertex, fragment);
    if (!write_file(path(id), data)) {
        ++store_failures_;
        return;
    }
    ++stored_;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.insert(id);
    }
    binary.resize(static_cast<std::size_t>(written));
    keep(id, std::make_shared<Binary>(Binary{source_check(vertex, fragment), format, std::move(binary)}));
}

GlesProgramCacheStats GlesProgramCache::stats() const {
    return {hits_.load(), misses_.load(), rejected_.load(), stored_.load(), store_failures_.load()};
}

namespace {
unsigned compile(GLenum kind, const std::string& source) {
    const auto shader = glCreateShader(kind);
    if (!shader) throw std::runtime_error("GLES shader allocation failed");
    const char* text = source.c_str(); glShaderSource(shader, 1, &text, nullptr); glCompileShader(shader);
    GLint ok = 0; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096]{}; glGetShaderInfoLog(shader, sizeof log, nullptr, log); glDeleteShader(shader);
        throw std::runtime_error(std::string("GLES shader: ") + log);
    }
    return shader;
}
} // namespace

const ProgramWork& program_work() { return work; }

unsigned link_program(const std::string& vertex_source, const std::string& fragment_source, GlesProgramCache& cache) {
    if (const auto cached = cache.load(vertex_source, fragment_source)) return cached;
    Timed timed{work.driver_ms};
    ++work.compiled;
    GLuint vertex = 0, fragment = 0, program = 0;
    try {
        vertex = compile(GL_VERTEX_SHADER, vertex_source);
        fragment = compile(GL_FRAGMENT_SHADER, fragment_source);
        program = glCreateProgram();
        if (!program) throw std::runtime_error("GLES program allocation failed");
        glAttachShader(program, vertex); glAttachShader(program, fragment);
        cache.prepare(program); glLinkProgram(program);
        GLint ok = 0; glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[4096]{}; glGetProgramInfoLog(program, sizeof log, nullptr, log);
            throw std::runtime_error(std::string("GLES link: ") + log);
        }
        glDeleteShader(vertex); glDeleteShader(fragment);
        cache.store(program, vertex_source, fragment_source);
        return program;
    } catch (...) {
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        if (program) glDeleteProgram(program);
        throw;
    }
}

} // namespace starlet::gx
