// IOS request dispatch: reads a request from guest memory, routes it to the service or open
// handle it names and writes the reply back as IOS does: the result at +4, the request's own
// command at +8 (where the descriptor was) and kReply at +0.
#include "kernel.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>

namespace starlet::ios {
namespace {

constexpr int kMaxFds = 24;
constexpr std::uint32_t kMaxPath = 64, kMaxVectors = 64;
constexpr std::uint64_t kRequestNs = 20000;   // a typical request's turnaround

std::map<std::string, Service*> services;
Service* files = nullptr;
std::unique_ptr<Handle> fds[kMaxFds];
std::map<std::uint32_t, std::int32_t> results;   // replies not yet written, by request address
Host* current = nullptr;
Config running;
std::uint64_t generation = 0;

const char* command_name(std::uint32_t c) {
    static const char* names[] = {"?", "open", "close", "read", "write", "seek", "ioctl", "ioctlv", "reply"};
    return c < 9 ? names[c] : "?";
}

void finish(const Request& r, std::int32_t value, std::uint64_t delay_ns) {
    if (running.verbosity) log("IOS: %08x %s fd %d -> %d\n", r.address, command_name(r.command), r.fd, value);
    const std::uint32_t address = r.address;
    schedule_in(delay_ns ? delay_ns : kRequestNs, [address, value] {
        results[address] = value;
        current->reply(address);
    });
}

Result open(Request& r) {
    std::string path;
    if (!string_at(r.arg[0], kMaxPath, path)) {
        log("IOS: open of a path without an end in %u bytes\n", kMaxPath);
        return done(kEInval);
    }
    const std::uint32_t mode = r.arg[1];
    int fd = 0;
    while (fd < kMaxFds && fds[fd]) ++fd;
    if (fd == kMaxFds) return done(kEMax);
    std::int32_t error = kENoent;
    std::unique_ptr<Handle> handle;
    if (auto it = services.find(path); it != services.end()) handle = it->second->open(path, mode, error);
    else if (path.rfind("/dev/", 0) != 0 && files) handle = files->open(path, mode, error);
    if (running.verbosity || !handle) log("IOS: open %s mode %u -> %d\n", path.c_str(), mode, handle ? fd : error);
    if (!handle) return done(error);
    fds[fd] = std::move(handle);
    return done(fd);
}

Result dispatch(Request& r) {
    if (r.command == kOpen) return open(r);
    if (r.fd < 0 || r.fd >= kMaxFds || !fds[r.fd]) {
        log("IOS: %s on closed descriptor %d\n", command_name(r.command), r.fd);
        return done(kEInval);
    }
    Handle& h = *fds[r.fd];
    switch (r.command) {
    case kClose:
        h.close();
        fds[r.fd].reset();
        return done(kOk);
    case kRead: return h.read(r);
    case kWrite: return h.write(r);
    case kSeek: return h.seek(r);
    case kIoctl: return h.ioctl(r);
    case kIoctlv: {
        if (r.arg[1] > kMaxVectors || r.arg[2] > kMaxVectors - r.arg[1]) return done(kEInval);
        const std::uint32_t count = r.arg[1] + r.arg[2];
        for (std::uint32_t i = 0; i < count; ++i) {
            const Vec v{load32(r.arg[3] + i * 8), load32(r.arg[3] + i * 8 + 4)};
            (i < r.arg[1] ? r.in : r.io).push_back(v);
        }
        return h.ioctlv(r);
    }
    default:
        log("IOS: unknown command %u\n", r.command);
        return done(kEInval);
    }
}

} // namespace

void add_service(const std::string& path, Service* s) { services[path] = s; }
void set_file_service(Service* s) { files = s; }

Host& host() { return *current; }
const Config& config() { return running; }

void log(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    std::size_t n = std::strlen(line);
    if (n && line[n - 1] == '\n') line[n - 1] = '\0';
    current->log(line);
}

// A callback scheduled before stop() does nothing.
void schedule_in(std::uint64_t delay_ns, std::function<void()> run) {
    current->schedule(delay_ns, [run = std::move(run), at = generation] {
        if (current && at == generation) run();
    });
}

bool disc_read(std::uint64_t offset, void* destination, std::size_t size) {
    if (!running.disc) return false;
    try {
        running.disc->read(offset, destination, size);
        return true;
    } catch (const disc::DiscError& e) {
        log("disc read %llx+%zx: %s", static_cast<unsigned long long>(offset), size, e.what());
        return false;
    }
}

bool partition_read(std::uint64_t offset, void* destination, std::size_t size) {
    if (!running.volume) return false;
    try {
        running.volume->read(offset, destination, size);
        return true;
    } catch (const disc::DiscError& e) {
        log("partition read %llx+%zx: %s", static_cast<unsigned long long>(offset), size, e.what());
        return false;
    }
}

std::uint8_t* bytes(std::uint32_t physical, std::uint32_t size) { return current->memory(physical, size); }
std::uint32_t load32(std::uint32_t physical) {
    const std::uint8_t* p = bytes(physical, 4);
    return p ? std::uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3] : 0;
}
void store32(std::uint32_t physical, std::uint32_t v) {
    if (std::uint8_t* p = bytes(physical, 4)) {
        p[0] = std::uint8_t(v >> 24);
        p[1] = std::uint8_t(v >> 16);
        p[2] = std::uint8_t(v >> 8);
        p[3] = std::uint8_t(v);
    }
}
bool put32(const Vec& v, std::uint32_t value) {
    const std::uint8_t b[4] = {std::uint8_t(value >> 24), std::uint8_t(value >> 16), std::uint8_t(value >> 8),
                               std::uint8_t(value)};
    return v.size >= 4 && write_guest(v.address, b, 4);
}
bool string_at(std::uint32_t physical, std::uint32_t max, std::string& out) {
    out.clear();
    for (std::uint32_t i = 0; i < max; ++i) {
        const std::uint8_t* p = bytes(physical + i, 1);
        if (!p) return false;
        if (!*p) return true;
        out.push_back(static_cast<char>(*p));
    }
    return false;
}

bool write_guest(std::uint32_t physical, const void* data, std::uint32_t size) {
    if (!size) return true;
    std::uint8_t* p = bytes(physical, size);
    if (!p) return false;
    current->before_write(physical, size);
    std::memcpy(p, data, size);
    return true;
}

void complete(const Request& r, std::int32_t value, std::uint64_t delay_ns) { finish(r, value, delay_ns); }

void submit(std::uint32_t address) {
    Request r;
    r.address = address;
    r.command = load32(address);
    r.fd = static_cast<std::int32_t>(load32(address + 8));
    for (int i = 0; i < 5; ++i) r.arg[i] = load32(address + 12 + 4 * i);
    if (running.verbosity > 1)
        log("IOS: %08x %s fd %d args %08x %08x %08x %08x %08x\n", address, command_name(r.command), r.fd, r.arg[0],
            r.arg[1], r.arg[2], r.arg[3], r.arg[4]);
    const Result result = dispatch(r);
    if (!result.pending) finish(r, result.value, result.delay_ns);
}

void write_reply(std::uint32_t address) {
    const std::uint32_t command = load32(address);
    auto it = results.find(address);
    const std::int32_t value = it == results.end() ? kEInval : it->second;
    if (it != results.end()) results.erase(it);
    current->before_write(address, 12);
    store32(address + 4, static_cast<std::uint32_t>(value));
    store32(address + 8, command);
    store32(address, kReply);
}

const Title& title() { return running.title; }

void start(Host& h, Config c) {
    if (current) throw std::logic_error("IOS already started");
    current = &h;
    running = std::move(c);
    ++generation;
    try {
        add_es();
        add_fs(running.nand);
        add_di();
        add_stm();
        add_bluetooth();
    } catch (...) {
        stop();
        throw;
    }
}

void stop() noexcept {
    for (auto& fd : fds) fd.reset();
    services.clear();
    files = nullptr;
    results.clear();
    running = {};
    current = nullptr;
    ++generation;
}

} // namespace starlet::ios
