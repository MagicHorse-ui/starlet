// /dev/stm: power and reset. The event hook stays pending until the hook is released, since
// nobody presses the console's buttons; the immediate commands (dimming, LED, shutdown) are
// accepted and ignored. After WiiBrew's /dev/stm pages.
#include "kernel.hpp"

#include <optional>

namespace starlet::ios {
namespace {

std::optional<Request> hook;

class EventHook final : public Handle {
public:
    Result ioctl(const Request& r) override {
        if (r.arg[0] != 0x1000 || hook) return done(kEExist);
        hook = r;
        return later();
    }
};

class Immediate final : public Handle {
public:
    Result ioctl(const Request& r) override {
        if (r.arg[0] == 0x3002 && hook) {   // release the event hook
            complete(*hook, 0);
            hook.reset();
        } else if (r.arg[0] != 0x3002 && r.arg[0] != 0x5001 && r.arg[0] != 0x6002) {
            log("IOS: /dev/stm/immediate ioctl %x\n", r.arg[0]);
        }
        return done(kOk);
    }
};

template <class H>
struct StmService final : Service {
    std::unique_ptr<Handle> open(const std::string&, std::uint32_t, std::int32_t&) override {
        return std::make_unique<H>();
    }
};
StmService<EventHook> eventhook_service;
StmService<Immediate> immediate_service;

} // namespace

void add_stm() {
    hook.reset();
    add_service("/dev/stm/eventhook", &eventhook_service);
    add_service("/dev/stm/immediate", &immediate_service);
}

} // namespace starlet::ios
