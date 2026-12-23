// starlet-program-list OUT LIST...: writes one entry per distinct program of the lists to OUT, which may be one of them.
#include "starlet/gx/gles/program_builder.hpp"
#include "starlet/gx/gles/program_list.hpp"

#include <cstdio>
#include <exception>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace sg = starlet::gx;

namespace {
// The sources on devices of every framebuffer fetch: programs equal on one can differ on another.
std::string sources(const std::vector<std::uint32_t>& words) {
    std::string all;
    for (auto fetch : {sg::FramebufferFetch::none, sg::FramebufferFetch::arm, sg::FramebufferFetch::ext}) {
        try {
            if (const auto p = sg::plan_listed_program(words, fetch)) all += p->vertex + '\0' + p->fragment;
        } catch (const std::exception&) {}
        all += '\1';
    }
    return all.size() == 3 ? std::string() : all;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: starlet-program-list OUT LIST...\n");
        return 2;
    }
    std::set<std::vector<std::uint32_t>> seen;
    std::unordered_set<std::string> programs;
    std::vector<std::vector<std::uint32_t>> kept;
    std::size_t unusable = 0;
    for (int n = 2; n < argc; ++n) {
        const auto list = sg::read_program_list(argv[n]);
        if (list.empty()) {
            std::fprintf(stderr, "starlet-program-list: %s: no program list\n", argv[n]);
            return 1;
        }
        const auto before = kept.size();
        for (const auto& words : list) {
            if (!seen.insert(words).second) continue;
            if (words[0] != sg::internal_program_word) {
                const auto source = sources(words);
                if (source.empty()) { ++unusable; continue; }
                if (!programs.insert(source).second) continue;
            }
            kept.push_back(words);
        }
        std::printf("%s: %zu listed, %zu new programs\n", argv[n], list.size(), kept.size() - before);
    }
    const std::string out = argv[1], temporary = out + ".tmp";
    std::remove(temporary.c_str());
    {
        sg::ProgramList list(temporary);
        for (const auto& words : kept) list.record(words);
    }
    if (sg::read_program_list(temporary).size() != kept.size() || std::rename(temporary.c_str(), out.c_str()) != 0) {
        std::fprintf(stderr, "starlet-program-list: cannot write %s\n", out.c_str());
        return 1;
    }
    std::printf("%s: %zu programs, %zu unusable entries left out\n", out.c_str(), kept.size(), unusable);
    return 0;
}
