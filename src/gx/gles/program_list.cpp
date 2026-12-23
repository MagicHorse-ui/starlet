#include "starlet/gx/gles/program_list.hpp"

#include <cstdlib>
#include <cstring>

namespace starlet::gx {
namespace {
constexpr char header[] = "# starlet program list 1\n";
// Header of lists written under the format's former name; the layout is the same.
constexpr char earlier_header[] = "# galaxy program list 1\n";

std::uint64_t key(const std::vector<std::uint32_t>& words) {
    std::uint64_t h = 14695981039346656037ull;
    for (auto w : words) { h ^= w; h *= 1099511628211ull; h ^= h >> 29; }
    return h;
}
} // namespace

std::vector<std::vector<std::uint32_t>> read_program_list(const std::string& path) {
    std::vector<std::vector<std::uint32_t>> lists;
    auto* file = std::fopen(path.c_str(), "r");
    if (!file) return lists;
    std::string line;
    char buffer[1024];
    bool known_format = false;
    while (std::fgets(buffer, sizeof buffer, file)) {
        line += buffer;
        if (line.empty() || line.back() != '\n') continue;
        if (line == header || line == earlier_header) known_format = true;
        else if (known_format && line[0] != '#') {
            std::vector<std::uint32_t> words;
            const char* at = line.c_str();
            char* end = nullptr;
            for (unsigned long v; (v = std::strtoul(at, &end, 16)), end != at; at = end) words.push_back(static_cast<std::uint32_t>(v));
            if (!words.empty()) lists.push_back(std::move(words));
        }
        line.clear();
    }
    std::fclose(file);
    return lists;
}

std::shared_ptr<const DirectProgram> plan_listed_program(std::vector<std::uint32_t> words, FramebufferFetch fetch) {
    if (words.empty()) return nullptr;
    // A batched variant with options ends with them after the batched word.
    std::uint32_t options = 0;
    if (words.size() == 103 && words[101] == batched_program_word && words[102] && !(words[102] & ~batched_options_mask)) {
        options = words.back();
        words.pop_back();
    }
    const bool batched = words.size() == 102 && words.back() == batched_program_word;
    const bool instanced = words.size() == 102 && words.back() == instanced_program_word;
    if (batched || instanced) words.pop_back();
    words[0] = (words[0] & ~0xf0000u) | (static_cast<std::uint32_t>(fetch) << 16);
    State state;
    VertexLayout layout;
    std::uint8_t latched = 0;
    if (!direct_program_state(words, state, layout, &latched)) return nullptr;
    // Batched variants plan without the latch, as the renderer plans them.
    auto planned = plan_direct_program(state, layout, fetch, DirectShading::fast, batched, batched ? 0 : latched, instanced, options);
    return planned ? std::move(planned.program) : nullptr;
}

ProgramList::ProgramList(std::string path) : path_(std::move(path)) {
    for (const auto& words : read_program_list(path_)) known_.insert(key(words));
}

ProgramList::~ProgramList() {
    if (file_) std::fclose(file_);
}

void ProgramList::record(const std::vector<std::uint32_t>& words) {
    if (failed_ || !known_.insert(key(words)).second) return;
    if (!file_) {
        file_ = std::fopen(path_.c_str(), "a+");
        if (!file_) { failed_ = true; return; }
        std::fseek(file_, 0, SEEK_END);
        if (std::ftell(file_) == 0) std::fputs(header, file_);
        else {
            // A line cut short by an earlier exit stays unparsable instead of joining this one.
            std::fseek(file_, -1, SEEK_END);
            const bool complete = std::fgetc(file_) == '\n';
            std::fseek(file_, 0, SEEK_END);
            if (!complete) std::fputc('\n', file_);
        }
    }
    for (std::size_t i = 0; i < words.size(); ++i) std::fprintf(file_, i ? " %x" : "%x", words[i]);
    std::fputc('\n', file_);
    std::fflush(file_);
}

} // namespace starlet::gx
