// /dev/stm: power and reset. The event hook stays pending until the hook is released, since
// nobody presses the console's buttons; screen dimming and the disc slot LED are accepted and
// ignored, and every other command (reset, shutdown, idle mode) fails. Ioctl numbers after
// WiiBrew's /dev/stm pages.
#include "kernel.hpp"

#include <optional>

namespace starlet::ios {
namespace {

std::optional<Request> hook;

class EventHook final : public Handle {
public:
    Result ioctl(const Request& r) override {
        if (r.arg[0] != 0x1000) {
            log("IOS: /dev/stm/eventhook ioctl %x unknown\n", r.arg[0]);
            return done(kEInval);
        }
        if (hook) return done(kEExist);
        hook = r;
        return later();
    }
};

class Immediate final : public Handle {
public:
    Result ioctl(const Request& r) override {
        switch (r.arg[0]) {
        case 0x3002:   // Release: the event hook returns
            if (hook) {
                complete(*hook, 0);
                hook.reset();
            }
            return done(kOk);
        case 0x5001:   // VIDimming
        case 0x6001:   // LEDFlash
        case 0x6002:   // LEDMode
            return done(kOk);
        default:
            log("IOS: /dev/stm/immediate ioctl %x not served\n", r.arg[0]);
            return done(kEInval);
        }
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
