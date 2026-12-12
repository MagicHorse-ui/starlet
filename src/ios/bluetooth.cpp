// /dev/usb/oh1/57e/305: the Wii's Bluetooth controller, emulated at the HCI level, with one
// Wii Remote that is already paired (SYSCONF BT.DINF) and connects once the stack enables page
// scan. The remote has no extension and no pointer; it reports the buttons and shaking of
// Host::remote(0). After WiiBrew's /dev/usb/oh1 and Wiimote pages and the Bluetooth core
// specification (HCI, L2CAP).
#include "kernel.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace starlet::ios {
namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint8_t kHostAddress[6] = {0x4D, 0x52, 0x1B, 0x9B, 0x19, 0x00};   // wire order
constexpr std::uint16_t kHandle = 0x0100;
constexpr std::uint16_t kAclMtu = 339, kAclPackets = 10;
constexpr char kRemoteName[] = "Nintendo RVL-CNT-01";
constexpr std::uint16_t kPsmSdp = 0x0001, kPsmControl = 0x0011, kPsmInterrupt = 0x0013;
constexpr std::uint64_t kReportNs = 5000000;   // 200 reports per second
constexpr std::size_t kMaxQueued = 256;         // packets nobody read yet; the oldest go first

void le16(Bytes& b, std::uint16_t v) { b.push_back(v & 0xFF); b.push_back(v >> 8); }
std::uint16_t get_le16(const std::uint8_t* p) { return p[0] | (p[1] << 8); }
void append(Bytes& b, const std::uint8_t* p, std::size_t n) { b.insert(b.end(), p, p + n); }
void remote_wire_address(std::uint8_t out[6]) {
    for (int i = 0; i < 6; ++i) out[i] = kRemoteAddress[5 - i];
}

struct Channel {
    std::uint16_t psm = 0, local = 0, remote = 0;
    bool connected = false, we_configured = false, they_configured = false;
    bool open() const { return connected && we_configured && they_configured; }
};

class Bluetooth {
public:

    Result control(const Request& r) {
        if (r.in.size() < 6 || r.io.empty()) return done(kEInval);
        const std::uint8_t* p = bytes(r.io[0].address, r.io[0].size);
        if (!p || r.io[0].size < 3) return done(kEInval);
        command(get_le16(p), p + 3, std::min<std::uint32_t>(p[2], r.io[0].size - 3));
        return done(static_cast<std::int32_t>(r.io[0].size));
    }

    Result transfer(const Request& r) {
        if (r.in.empty() || r.io.empty()) return done(kEInval);
        const std::uint8_t* ep = bytes(r.in[0].address, 1);
        if (!ep) return done(kEInval);
        switch (*ep) {
        case 0x81:
            if (config().trace_bluetooth) log("BT: event read posted (%zu queued)\n", events_.size());
            event_reads_.push_back(r);
            pump();
            return later();
        case 0x82: acl_reads_.push_back(r); pump(); return later();
        case 0x02: {
            const std::uint8_t* p = bytes(r.io[0].address, r.io[0].size);
            if (!p) return done(kEInval);
            acl_out(p, r.io[0].size);
            return done(static_cast<std::int32_t>(r.io[0].size));
        }
        default:
            log("IOS: bluetooth endpoint %02x\n", *ep);
            return done(kEInval);
        }
    }

    void close() {
        for (auto* reads : {&event_reads_, &acl_reads_}) {
            for (const Request& r : *reads) complete(r, kEInval);
            reads->clear();
        }
    }

private:
    std::deque<Bytes> events_, acl_;
    std::deque<Request> event_reads_, acl_reads_;
    bool page_scan_ = false, connecting_ = false, connected_ = false;
    Channel control_, interrupt_, sdp_;
    std::uint16_t next_cid_ = 0x0040;
    std::uint8_t next_ident_ = 1;
    bool reporting_ = false;
    std::uint32_t dropped_ = 0;
    std::uint32_t report_run_ = 0;   // a tick from an earlier run stops

    // Remote state.
    std::uint8_t mode_ = 0x30, leds_ = 0;
    bool continuous_ = false, ir_ = false, speaker_ = false, mute_ = false;
    std::uint16_t last_buttons_ = 0xFFFF;
    std::uint32_t shake_phase_ = 0;
    std::array<std::uint8_t, 0x1700> eeprom_ = initial_eeprom();
    std::array<std::uint8_t, 0x100> speaker_regs_ = {}, ir_regs_ = {};

    static std::array<std::uint8_t, 0x1700> initial_eeprom() {
        std::array<std::uint8_t, 0x1700> e = {};
        // Accelerometer calibration, twice: zero g, packed low bits, one g, low bits, motor and
        // volume, checksum (sum + 0x55).
        const std::uint8_t cal[9] = {0x80, 0x80, 0x80, 0x00, 0x9A, 0x9A, 0x9A, 0x00, 0x40};
        for (std::uint32_t base : {0x16u, 0x20u}) {
            std::uint8_t sum = 0x55;
            for (int i = 0; i < 9; ++i) sum += e[base + i] = cal[i];
            e[base + 9] = sum;
        }
        return e;
    }

    // HCI.
    void deliver(std::deque<Bytes>& queue, std::deque<Request>& reads) {
        while (!queue.empty() && !reads.empty()) {
            const Request r = reads.front();
            reads.pop_front();
            Bytes& b = queue.front();
            const std::uint32_t n = std::min<std::uint32_t>(b.size(), r.io[0].size);
            if (n < b.size()) log("IOS: bluetooth packet of %zu bytes cut to %u\n", b.size(), n);
            if (config().trace_bluetooth) log("BT: delivered %02x (%u bytes)\n", b[0], n);
            write_guest(r.io[0].address, b.data(), n);
            queue.pop_front();
            complete(r, static_cast<std::int32_t>(n));
        }
    }
    void pump() {
        deliver(events_, event_reads_);
        deliver(acl_, acl_reads_);
    }
    void enqueue(std::deque<Bytes>& queue, Bytes b) {
        if (queue.size() == kMaxQueued) {
            if (!dropped_++) log("IOS: bluetooth: nobody reads; dropping the oldest packets\n");
            queue.pop_front();
        }
        queue.push_back(std::move(b));
        pump();
    }

    void event(std::uint8_t code, const Bytes& params) {
        if (config().trace_bluetooth) log("BT: event %02x\n", code);
        Bytes b = {code, static_cast<std::uint8_t>(params.size())};
        b.insert(b.end(), params.begin(), params.end());
        enqueue(events_, std::move(b));
    }
    void command_complete(std::uint16_t opcode, Bytes ret) {
        Bytes p = {1};
        le16(p, opcode);
        p.insert(p.end(), ret.begin(), ret.end());
        event(0x0E, p);
    }
    void command_status(std::uint16_t opcode, std::uint8_t status = 0) {
        Bytes p = {status, 1};
        le16(p, opcode);
        event(0x0F, p);
    }
    Bytes handle_event(std::uint8_t status = 0) {
        Bytes p = {status};
        le16(p, kHandle);
        return p;
    }
    Bytes address_event(std::uint8_t status, bool remote) {
        Bytes p = {status};
        std::uint8_t a[6];
        remote_wire_address(a);
        append(p, remote ? a : kHostAddress, 6);
        return p;
    }
    static Bytes name_field() {
        Bytes n(248, 0);
        std::memcpy(n.data(), kRemoteName, sizeof kRemoteName - 1);
        return n;
    }

    void command(std::uint16_t opcode, const std::uint8_t* p, std::uint32_t n) {
        if (config().trace_bluetooth) {
            std::string text;
            char hex[4];
            for (std::uint32_t i = 0; i < n && i < 24; ++i) text += (std::snprintf(hex, sizeof hex, " %02x", p[i]), hex);
            log("BT: command %04x:%s\n", opcode, text.c_str());
        }
        switch (opcode) {
        case 0x1001:   // Read_Local_Version_Information: Bluetooth 2.0, Broadcom
            command_complete(opcode, {0, 0x03, 0xA7, 0x40, 0x03, 0x0F, 0x00, 0x8F, 0x40});
            break;
        case 0x1003:   // Read_Local_Supported_Features
            command_complete(opcode, {0, 0xFF, 0xFF, 0x8D, 0xFE, 0x9B, 0xF9, 0x00, 0x80});
            break;
        case 0x1005: {   // Read_Buffer_Size
            Bytes r = {0};
            le16(r, kAclMtu);
            r.push_back(64);
            le16(r, kAclPackets);
            le16(r, 0);
            command_complete(opcode, r);
            break;
        }
        case 0x1009:   // Read_BD_ADDR
            command_complete(opcode, address_event(0, false));
            break;
        case 0x0C14: {   // Read_Local_Name
            Bytes r = {0};
            Bytes name(248, 0);
            std::memcpy(name.data(), "Wii", 3);
            r.insert(r.end(), name.begin(), name.end());
            command_complete(opcode, r);
            break;
        }
        case 0x0C0D: {   // Read_Stored_Link_Key: the stack counts a remote as paired only with a key
            Bytes keys = {1};
            std::uint8_t a[6];
            remote_wire_address(a);
            append(keys, a, 6);
            keys.insert(keys.end(), 16, 0);
            event(0x15, keys);   // Return_Link_Keys
            command_complete(opcode, {0, 0xFF, 0x00, 0x01, 0x00});
            break;
        }
        case 0x0C12:   // Delete_Stored_Link_Key
            command_complete(opcode, {0, 0, 0});
            break;
        case 0x0C11:   // Write_Stored_Link_Key
            command_complete(opcode, {0, n ? p[0] : std::uint8_t(0)});
            break;
        case 0x0C19:   // Read_Scan_Enable
            command_complete(opcode, {0, static_cast<std::uint8_t>(page_scan_ ? 2 : 0)});
            break;
        case 0x0C1A:   // Write_Scan_Enable
            page_scan_ = n && (p[0] & 2);
            command_complete(opcode, {0});
            if (page_scan_ && !connected_ && !connecting_) {
                connecting_ = true;
                schedule_in(1000000000, [this] { request_connection(); });
            }
            break;
        case 0x0409:   // Accept_Connection_Request
            command_status(opcode);
            if (n >= 7 && p[6] == 0) event(0x12, [&] { Bytes e = address_event(0, true); e.push_back(0); return e; }());
            connection_complete();
            break;
        case 0x040A:   // Reject_Connection_Request
            command_status(opcode);
            connecting_ = false;
            log("IOS: bluetooth: the stack refused the Wii Remote (reason %02x)\n", n >= 7 ? p[6] : 0);
            event(0x03, [&] { Bytes e = {0x0F}; le16(e, kHandle); std::uint8_t a[6]; remote_wire_address(a); append(e, a, 6); e.push_back(1); e.push_back(0); return e; }());
            break;
        case 0x0406:   // Disconnect
            command_status(opcode);
            disconnect(n >= 3 ? p[2] : 0x16);
            break;
        case 0x040B:   // Link_Key_Request_Reply
        case 0x040C:   // Link_Key_Request_Negative_Reply
            command_complete(opcode, address_event(0, true));
            if (opcode == 0x040B) event(0x06, handle_event());
            break;
        case 0x040D:   // PIN_Code_Request_Reply
        case 0x040E:   // PIN_Code_Request_Negative_Reply
            command_complete(opcode, address_event(0, true));
            break;
        case 0x040F: {   // Change_Connection_Packet_Type
            command_status(opcode);
            Bytes e = handle_event();
            e.push_back(n >= 4 ? p[2] : 0x18);
            e.push_back(n >= 4 ? p[3] : 0xCC);
            event(0x1D, e);
            break;
        }
        case 0x0411:   // Authentication_Requested
            command_status(opcode);
            event(0x17, [&] { Bytes e; std::uint8_t a[6]; remote_wire_address(a); append(e, a, 6); return e; }());
            break;
        case 0x0413: {   // Set_Connection_Encryption
            command_status(opcode);
            Bytes e = handle_event();
            e.push_back(n >= 3 ? p[2] : 0);
            event(0x08, e);
            break;
        }
        case 0x0419: {   // Remote_Name_Request
            command_status(opcode);
            Bytes e = address_event(0, true);
            Bytes name = name_field();
            e.insert(e.end(), name.begin(), name.end());
            event(0x07, e);
            break;
        }
        case 0x041B: {   // Read_Remote_Supported_Features
            command_status(opcode);
            Bytes e = handle_event();
            const std::uint8_t features[8] = {0xBC, 0x02, 0x04, 0x38, 0x08, 0x00, 0x00, 0x00};
            append(e, features, 8);
            event(0x0B, e);
            break;
        }
        case 0x041D: {   // Read_Remote_Version_Information
            command_status(opcode);
            Bytes e = handle_event();
            e.push_back(0x02);
            le16(e, 0x000F);
            le16(e, 0x0229);
            event(0x0C, e);
            break;
        }
        case 0x041F: {   // Read_Clock_Offset
            command_status(opcode);
            Bytes e = handle_event();
            le16(e, 0x3818);
            event(0x1C, e);
            break;
        }
        case 0x0803: {   // Sniff_Mode
            command_status(opcode);
            Bytes e = handle_event();
            e.push_back(2);
            le16(e, n >= 4 ? get_le16(p + 2) : 0x0008);
            event(0x14, e);
            break;
        }
        case 0x0804: {   // Exit_Sniff_Mode
            command_status(opcode);
            Bytes e = handle_event();
            e.push_back(0);
            le16(e, 0);
            event(0x14, e);
            break;
        }
        case 0x080D:   // Write_Link_Policy_Settings
        case 0x0C28:   // Write_Automatic_Flush_Timeout
        case 0x0C37:   // Write_Link_Supervision_Timeout
            command_complete(opcode, handle_event());
            break;
        case 0x0401:   // Inquiry: no new devices around
            command_status(opcode);
            schedule_in(1000000000, [this] { event(0x01, {0}); });
            break;
        case 0x0C03:   // Reset
        case 0x0C0A:   // Write_PIN_Type
        case 0x0C13:   // Write_Local_Name
        case 0x0C18:   // Write_Page_Timeout
        case 0x0C24:   // Write_Class_Of_Device
        case 0x0C33:   // Host_Buffer_Size
        case 0x0C43:   // Write_Inquiry_Scan_Type
        case 0x0C45:   // Write_Inquiry_Mode
        case 0x0C47:   // Write_Page_Scan_Type
        case 0xFC4C:   // Broadcom vendor commands the Wii's stack sends at start-up
        case 0xFC4F:
            command_complete(opcode, {0});
            break;
        default:
            log("IOS: bluetooth HCI command %04x unknown\n", opcode);
            command_complete(opcode, {0x01});   // Unknown HCI Command
            break;
        }
    }

    void request_connection() {
        if (connected_ || !page_scan_) {
            connecting_ = false;
            return;
        }
        Bytes e;
        std::uint8_t a[6];
        remote_wire_address(a);
        append(e, a, 6);
        const std::uint8_t remote_class[3] = {0x00, 0x04, 0x48};
        append(e, remote_class, 3);
        e.push_back(1);   // ACL
        event(0x04, e);
    }

    void connection_complete() {
        connecting_ = false;
        connected_ = true;
        Bytes e = handle_event();
        std::uint8_t a[6];
        remote_wire_address(a);
        append(e, a, 6);
        e.push_back(1);
        e.push_back(0);
        event(0x03, e);
        // A Wii Remote reconnecting opens its HID channels itself.
        schedule_in(200000000, [this] {
            if (connected_ && !control_.connected && !control_.local) open_channel(control_, kPsmControl);
        });
    }

    void disconnect(std::uint8_t reason) {
        if (!connected_) return;
        connected_ = false;
        control_ = interrupt_ = sdp_ = {};
        stop_reports();
        Bytes e = handle_event();
        e.push_back(reason);
        event(0x05, e);
    }

    // ACL and L2CAP.
    void acl_out(const std::uint8_t* p, std::uint32_t n) {
        if (n < 4) return;
        const std::uint16_t header = get_le16(p), length = get_le16(p + 2);
        if (((header >> 12) & 3) == 1) log("IOS: bluetooth: fragmented ACL packet dropped\n");
        else if (n >= 8u && length >= 4) {
            const std::uint16_t l2_length = get_le16(p + 4), cid = get_le16(p + 6);
            const std::uint8_t* data = p + 8;
            const std::uint32_t size = std::min<std::uint32_t>(l2_length, n - 8);
            if (cid == 0x0001) signal(data, size);
            else if (cid == control_.local && control_.open()) hid_control(data, size);
            else if (cid == interrupt_.local && interrupt_.open()) hid_interrupt(data, size);
            else if (cid == sdp_.local) log("IOS: bluetooth: SDP request ignored\n");
        }
        Bytes e = {1};
        le16(e, kHandle);
        le16(e, 1);
        event(0x13, e);   // Number_Of_Completed_Packets
    }

    void send_l2cap(std::uint16_t cid, const Bytes& payload) {
        Bytes b;
        le16(b, kHandle | 0x2000);
        le16(b, static_cast<std::uint16_t>(payload.size() + 4));
        le16(b, static_cast<std::uint16_t>(payload.size()));
        le16(b, cid);
        b.insert(b.end(), payload.begin(), payload.end());
        enqueue(acl_, std::move(b));
    }
    void send_signal(std::uint8_t code, std::uint8_t ident, const Bytes& data) {
        Bytes s = {code, ident};
        le16(s, static_cast<std::uint16_t>(data.size()));
        s.insert(s.end(), data.begin(), data.end());
        send_l2cap(0x0001, s);
    }
    Channel* by_local(std::uint16_t cid) {
        for (Channel* c : {&control_, &interrupt_, &sdp_})
            if (c->local && c->local == cid) return c;
        return nullptr;
    }
    Channel* by_psm(std::uint16_t psm) {
        return psm == kPsmControl ? &control_ : psm == kPsmInterrupt ? &interrupt_ : psm == kPsmSdp ? &sdp_ : nullptr;
    }

    void open_channel(Channel& c, std::uint16_t psm) {
        c = {};
        c.psm = psm;
        c.local = next_cid_++;
        Bytes d;
        le16(d, psm);
        le16(d, c.local);
        send_signal(0x02, next_ident_++, d);
    }
    void configure(Channel& c) {
        Bytes d;
        le16(d, c.remote);
        le16(d, 0);
        const std::uint8_t mtu[4] = {0x01, 0x02, 0xB9, 0x00};   // MTU 185
        append(d, mtu, 4);
        send_signal(0x04, next_ident_++, d);
    }
    void channel_progress() {
        if (control_.open() && !interrupt_.local) open_channel(interrupt_, kPsmInterrupt);
        if (control_.open() && interrupt_.open() && !reporting_) {
            last_buttons_ = 0xFFFF;
            reporting_ = true;
            schedule_tick();
        }
    }

    // The fixed part of each request and response read below.
    static std::uint16_t signal_size(std::uint8_t code) {
        switch (code) {
        case 0x02: case 0x06: return 4;
        case 0x03: case 0x05: return 6;
        case 0x04: return 2;
        default: return 0;
        }
    }
    void signal(const std::uint8_t* p, std::uint32_t n) {
        while (n >= 4) {
            const std::uint8_t code = p[0], ident = p[1];
            if (config().trace_bluetooth) log("BT: L2CAP signal %02x\n", code);
            const std::uint16_t length = get_le16(p + 2);
            const std::uint8_t* d = p + 4;
            if (length > n - 4) break;
            if (length < signal_size(code)) {
                Bytes r;
                le16(r, 0);   // command not understood
                send_signal(0x01, ident, r);
                p += 4 + length;
                n -= 4 + length;
                continue;
            }
            switch (code) {
            case 0x02: {   // Connection Request
                const std::uint16_t psm = get_le16(d), source = get_le16(d + 2);
                Channel* c = by_psm(psm);
                Bytes r;
                if (!c) {
                    le16(r, 0);
                    le16(r, source);
                    le16(r, 2);   // PSM not supported
                    le16(r, 0);
                    send_signal(0x03, ident, r);
                    break;
                }
                *c = {};
                c->psm = psm;
                c->local = next_cid_++;
                c->remote = source;
                c->connected = true;
                le16(r, c->local);
                le16(r, source);
                le16(r, 0);
                le16(r, 0);
                send_signal(0x03, ident, r);
                configure(*c);
                break;
            }
            case 0x03: {   // Connection Response
                const std::uint16_t dest = get_le16(d), source = get_le16(d + 2), result = get_le16(d + 4);
                Channel* c = by_local(source);
                if (c && result == 0) {
                    c->remote = dest;
                    c->connected = true;
                    configure(*c);
                } else if (c && result != 1) {
                    log("IOS: bluetooth: the stack refused channel %04x (result %u)\n", c->psm, result);
                }
                break;
            }
            case 0x04: {   // Configuration Request
                const std::uint16_t dest = get_le16(d);
                Channel* c = by_local(dest);
                Bytes r;
                le16(r, c ? c->remote : 0);
                le16(r, 0);
                le16(r, c ? 0 : 2);
                send_signal(0x05, ident, r);
                if (c) {
                    c->they_configured = true;
                    channel_progress();
                }
                break;
            }
            case 0x05: {   // Configuration Response
                const std::uint16_t source = get_le16(d), result = get_le16(d + 4);
                if (Channel* c = by_local(source); c && result == 0) {
                    c->we_configured = true;
                    channel_progress();
                }
                break;
            }
            case 0x06: {   // Disconnection Request
                const std::uint16_t dest = get_le16(d), source = get_le16(d + 2);
                Bytes r;
                le16(r, dest);
                le16(r, source);
                send_signal(0x07, ident, r);
                if (Channel* c = by_local(dest)) *c = {};
                if (!interrupt_.open()) stop_reports();
                break;
            }
            case 0x07:     // Disconnection Response
            case 0x01:     // Command Reject
                break;
            default: {
                Bytes r;
                le16(r, 0);   // command not understood
                send_signal(0x01, ident, r);
                break;
            }
            }
            p += 4 + length;
            n -= 4 + length;
        }
    }

    // HID.
    void hid_control(const std::uint8_t* p, std::uint32_t n) {
        if (!n) return;
        if ((p[0] & 0xF0) == 0x50) {   // SET_REPORT
            send_l2cap(control_.remote, {0x00});
            if (n > 1) output_report(p + 1, n - 1);
        }
    }
    void hid_interrupt(const std::uint8_t* p, std::uint32_t n) {
        if (n > 1 && p[0] == 0xA2) output_report(p + 1, n - 1);
    }

    void input_report(const Bytes& r) {
        if (!interrupt_.open()) return;
        Bytes b = {0xA1};
        b.insert(b.end(), r.begin(), r.end());
        send_l2cap(interrupt_.remote, b);
    }
    Bytes with_buttons(std::uint8_t id) {
        const std::uint16_t buttons = current_buttons();
        return {id, static_cast<std::uint8_t>(buttons >> 8), static_cast<std::uint8_t>(buttons)};
    }
    void ack(std::uint8_t report, std::uint8_t error = 0) {
        Bytes r = with_buttons(0x22);
        r.push_back(report);
        r.push_back(error);
        input_report(r);
    }
    void status_report() {
        Bytes r = with_buttons(0x20);
        r.push_back(static_cast<std::uint8_t>((leds_ << 4) | (ir_ ? 0x08 : 0) | (speaker_ ? 0x04 : 0)));
        r.push_back(0);
        r.push_back(0);
        r.push_back(0xC0);   // battery
        input_report(r);
    }

    void output_report(const std::uint8_t* p, std::uint32_t n) {
        const std::uint8_t id = p[0];
        const std::uint8_t* d = p + 1;
        if (config().trace_bluetooth) log("BT: output report %02x\n", id);
        const std::uint32_t size = n - 1;
        if (!size && id != 0x15) return;
        const bool wants_ack = size && (d[0] & 0x02);
        switch (id) {
        case 0x10: break;   // rumble
        case 0x11: leds_ = d[0] >> 4; if (wants_ack) ack(id); break;
        case 0x12:
            if (size >= 2) {
                continuous_ = d[0] & 0x04;
                mode_ = d[1];
                last_buttons_ = 0xFFFF;
            }
            if (wants_ack) ack(id);
            break;
        case 0x13: case 0x1A: ir_ = d[0] & 0x04; if (wants_ack) ack(id); break;
        case 0x14: speaker_ = d[0] & 0x04; if (wants_ack) ack(id); break;
        case 0x19: mute_ = d[0] & 0x04; if (wants_ack) ack(id); break;
        case 0x15: status_report(); break;
        case 0x16: if (size >= 21) write_memory(d); break;
        case 0x17: if (size >= 6) read_memory(d); break;
        case 0x18: break;   // speaker data
        default: log("IOS: Wii Remote output report %02x\n", id); break;
        }
    }

    std::uint8_t* registers(std::uint32_t address) {
        switch (address >> 16) {
        case 0xA2: return &speaker_regs_[address & 0xFF];
        case 0xB0: return &ir_regs_[address & 0xFF];
        default: return nullptr;   // 0xA4: no extension
        }
    }
    void write_memory(const std::uint8_t* d) {
        const bool regs = d[0] & 0x04;
        const std::uint32_t address = (d[1] << 16) | (d[2] << 8) | d[3];
        const std::uint32_t size = std::min<std::uint32_t>(d[4], 16);
        std::uint8_t error = 0;
        for (std::uint32_t i = 0; i < size; ++i) {
            if (regs) {
                if (std::uint8_t* r = registers(address + i)) *r = d[5 + i];
                else error = 7;
            } else if (address + i < eeprom_.size()) {
                eeprom_[address + i] = d[5 + i];
            } else {
                error = 8;
            }
        }
        ack(0x16, error);
    }
    void read_memory(const std::uint8_t* d) {
        const bool regs = d[0] & 0x04;
        const std::uint32_t address = (d[1] << 16) | (d[2] << 8) | d[3];
        std::uint32_t size = (d[4] << 8) | d[5];
        std::uint32_t offset = 0;
        do {
            const std::uint32_t chunk = std::min<std::uint32_t>(size - offset, 16);
            std::uint8_t error = 0, data[16] = {};
            for (std::uint32_t i = 0; i < chunk; ++i) {
                const std::uint32_t a = address + offset + i;
                if (regs) {
                    if (std::uint8_t* r = registers(a)) data[i] = *r;
                    else error = 7;
                } else if (a < eeprom_.size()) {
                    data[i] = eeprom_[a];
                } else {
                    error = 8;
                }
            }
            Bytes r = with_buttons(0x21);
            r.push_back(static_cast<std::uint8_t>(((chunk ? chunk - 1 : 0) << 4) | error));
            const std::uint32_t low = (address + offset) & 0xFFFF;
            r.push_back(static_cast<std::uint8_t>(low >> 8));
            r.push_back(static_cast<std::uint8_t>(low));
            append(r, data, 16);
            input_report(r);
            if (error) break;
            offset += chunk;
        } while (offset < size);
    }

    Remote remote() const { return host().remote(0); }
    std::uint16_t current_buttons() const {
        const Remote r = remote();
        return r.connected ? r.buttons : 0;
    }
    bool shaking() const {
        const Remote r = remote();
        return r.connected && r.shaking;
    }
    // Ten-bit acceleration: lying flat, face up (one g on Z), or swinging while shaken.
    void acceleration(std::uint16_t a[3]) {
        a[0] = a[1] = 0x200;
        a[2] = 0x268;
        if (shaking()) {
            const bool phase = (shake_phase_++ / 3) & 1;
            a[0] = phase ? 0x3FF : 0x000;
            a[1] = phase ? 0x000 : 0x3FF;
            a[2] = phase ? 0x3FF : 0x100;
        } else {
            shake_phase_ = 0;
        }
    }

    void schedule_tick() {
        schedule_in(kReportNs, [this, run = report_run_] {
            if (run == report_run_) report_tick();
        });
    }
    void stop_reports() {
        reporting_ = false;
        ++report_run_;
    }
    void report_tick() {
        schedule_tick();
        const std::uint16_t buttons = current_buttons();
        const bool moving = shaking() || shake_phase_;
        if (!continuous_ && buttons == last_buttons_ && !moving) return;
        last_buttons_ = buttons;
        data_report();
    }

    void data_report() {
        Bytes r = with_buttons(mode_);
        std::uint16_t a[3];
        acceleration(a);
        const bool accel = mode_ == 0x31 || mode_ == 0x33 || mode_ == 0x35 || mode_ == 0x37 || mode_ == 0x3E || mode_ == 0x3F;
        if (accel) {
            r[1] |= static_cast<std::uint8_t>((a[0] & 3) << 5);
            r[2] |= static_cast<std::uint8_t>(((a[1] >> 1) & 1) << 5 | ((a[2] >> 1) & 1) << 6);
            r.push_back(static_cast<std::uint8_t>(a[0] >> 2));
            r.push_back(static_cast<std::uint8_t>(a[1] >> 2));
            r.push_back(static_cast<std::uint8_t>(a[2] >> 2));
        }
        std::size_t ir = 0, ext = 0;
        switch (mode_) {
        case 0x30: case 0x31: break;
        case 0x32: ext = 8; break;
        case 0x33: ir = 12; break;
        case 0x34: ext = 19; break;
        case 0x35: ext = 16; break;
        case 0x36: ir = 10; ext = 9; break;
        case 0x37: ir = 10; ext = 6; break;
        case 0x3D: r.erase(r.begin() + 1, r.end()); ext = 21; break;
        default:
            log("IOS: Wii Remote report mode %02x\n", mode_);
            mode_ = 0x30;
            return;
        }
        r.insert(r.end(), ir, 0xFF);   // no pointer
        r.insert(r.end(), ext, 0x00);
        input_report(r);
    }
};

Bluetooth bluetooth;

class BluetoothHandle final : public Handle {
public:
    Result ioctlv(const Request& r) override {
        switch (r.arg[0]) {
        case 0: return bluetooth.control(r);
        case 1: case 2: return bluetooth.transfer(r);
        default:
            log("IOS: bluetooth ioctlv %x\n", r.arg[0]);
            return done(kEInval);
        }
    }
    void close() override { bluetooth.close(); }
};

struct BluetoothService final : Service {
    std::unique_ptr<Handle> open(const std::string&, std::uint32_t, std::int32_t&) override {
        return std::make_unique<BluetoothHandle>();
    }
} bluetooth_service;

} // namespace

void add_bluetooth() {
    bluetooth = Bluetooth{};
    add_service("/dev/usb/oh1/57e/305", &bluetooth_service);
}

} // namespace starlet::ios
