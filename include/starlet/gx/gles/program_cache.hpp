#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace starlet::gx {

struct GlesProgramCacheStats {
    std::uint64_t hits = 0, misses = 0, rejected = 0, stored = 0, store_failures = 0;
};

// Linked program binaries kept across runs in one directory, keyed by the GL
// driver's identity and the exact shader sources. Usable from any thread whose
// current context shares objects with the constructing one.
class GlesProgramCache {
public:
    // An empty directory, a missing parent directory or a driver without program
    // binary formats disables the cache: every load misses and nothing is stored.
    // Above max_entries, the least recently written entries are removed.
    explicit GlesProgramCache(std::string directory);
    static constexpr std::size_t max_entries = 4096;
    // Binaries kept in memory; programs beyond it are read from their files.
    static constexpr std::size_t max_kept_bytes = std::size_t(48) << 20;
    GlesProgramCache(const GlesProgramCache&) = delete;
    GlesProgramCache& operator=(const GlesProgramCache&) = delete;
    bool enabled() const { return enabled_; }
    // A linked program for these sources, or 0. Entries the driver no longer
    // accepts are deleted.
    unsigned load(const std::string& vertex, const std::string& fragment);
    // Before glLinkProgram, so the driver keeps the binary retrievable.
    void prepare(unsigned program) const;
    void store(unsigned program, const std::string& vertex, const std::string& fragment);
    // Whether an entry for these sources exists; it may still be rejected on load.
    bool contains(const std::string& vertex, const std::string& fragment) const;
    std::uint64_t key(const std::string& vertex, const std::string& fragment) const;
    bool contains(std::uint64_t key) const;
    std::vector<std::uint64_t> keys() const; // Of all entries, those of other drivers too.
    // Reads an entry into memory, so that load() needs no file. Any thread, no context needed.
    bool read_ahead(std::uint64_t key);
    std::size_t kept_bytes() const;
    GlesProgramCacheStats stats() const;

private:
    struct Binary {
        std::uint64_t check = 0; // A second hash of the sources, against key collisions.
        std::uint32_t format = 0;
        std::vector<unsigned char> bytes;
    };
    std::string path(std::uint64_t key) const;
    std::shared_ptr<const Binary> kept(std::uint64_t key) const;
    std::shared_ptr<const Binary> read(std::uint64_t key);
    void keep(std::uint64_t key, std::shared_ptr<const Binary>);
    void reject(std::uint64_t key);
    std::string directory_, identity_;
    bool enabled_ = false;
    mutable std::mutex mutex_;
    std::unordered_set<std::uint64_t> entries_; // The files in directory_.
    std::unordered_map<std::uint64_t, std::shared_ptr<const Binary>> kept_;
    std::size_t kept_bytes_ = 0;
    std::atomic<std::uint64_t> hits_{0}, misses_{0}, rejected_{0}, stored_{0}, store_failures_{0};
};

// What link_program and GlesProgramCache::load did on the calling thread since it started.
struct ProgramWork {
    unsigned loaded = 0, compiled = 0;
    double read_ms = 0, driver_ms = 0;
};
const ProgramWork& program_work();

// A linked program for these sources: the cached binary, or compiled, linked and
// stored. Throws on compile or link errors.
unsigned link_program(const std::string& vertex, const std::string& fragment, GlesProgramCache&);

} // namespace starlet::gx
