/* USB configuration descriptors (usb_config.hpp), changed at random; see changed_frames.hpp. */

#include "changed_frames.hpp"
#include "usb_config.hpp"

namespace usb = malum::usb;
using Item = usb::ConfigWalk::Item;

namespace {

enum : unsigned { kKeyboard = 1, kSecondHid = 2, kStorage = 4, kSuperSpeed = 8, kHub = 16 };
const unsigned kAllReached = 31;

/* The first byte is how many HID endpoints the driver still has room for; then the descriptor. */
void run(const uint8_t *input, size_t size) {
    if (!size) return;
    unsigned room = input[0] & 3u;
    const uint32_t count = static_cast<uint32_t>(size - 1 < 1024 ? size - 1 : 1024);
    const auto cfg = exact(input + 1, count);
    usb::ConfigWalk walk(cfg.get(), count);
    uint32_t last = 0;
    unsigned taken = 0;
    bool out_of_room = false;
    for (auto item = walk.next(); item != Item::End; item = walk.next()) {
        EXPECT(walk.pos >= last + 7 && walk.pos <= count);
        last = walk.pos;
        if (item == Item::Interface) {
            EXPECT(walk.report_len == 64);
            if (walk.if_class == usb::kClassHub) g_reached |= kHub;
            continue;
        }
        EXPECT(walk.in_hid_if && walk.if_class == usb::kClassHid);
        EXPECT(walk.ep_mps <= 0x7ff && walk.ep_attr <= 3);
        EXPECT(walk.ep_addr & 0x0fu); /* never the control endpoint */
        if (!(walk.ep_addr & 0x80u) || walk.ep_attr != 3) continue;
        if (!room--) {
            out_of_room = true;
            break;
        }
        walk.in_hid_if = false;
        g_reached |= taken++ ? kSecondHid : kKeyboard;
    }
    if (!out_of_room) {
        const uint32_t end = walk.pos;
        EXPECT(walk.next() == Item::End && walk.pos == end);
    }
    EXPECT(!walk.msc_in.address || (walk.msc_in.address & 0x80u));
    EXPECT(!(walk.msc_out.address & 0x80u));
    for (const auto &ep : {walk.msc_in, walk.msc_out}) {
        EXPECT(ep.mps && ep.mps <= 0x7ff && ep.burst <= 15);
        EXPECT(!ep.address || (ep.address & 0x0fu));
    }
    if (walk.msc_in.address && walk.msc_out.address) {
        EXPECT(walk.msc_proto == usb::kMscProtoBbb);
        g_reached |= walk.msc_in.burst && walk.msc_out.burst ? kStorage | kSuperSpeed : kStorage;
    }
}

Bytes interface(uint8_t number, uint8_t cls, uint8_t sub, uint8_t proto) {
    return {9, 4, number, 0, 1, cls, sub, proto, 0};
}

Bytes endpoint(uint8_t address, uint8_t attributes, uint16_t mps, uint8_t interval) {
    return {7, 5, address, attributes, uint8_t(mps), uint8_t(mps >> 8), interval};
}

Bytes hid(uint16_t report) {
    return {9, 0x21, 0x11, 1, 0, 1, 0x22, uint8_t(report), uint8_t(report >> 8)};
}

Bytes config(uint8_t room, const std::vector<Bytes> &parts) {
    Bytes out{room, 9, 2, 0, 0, 1, 1, 0, 0xa0, 50};
    for (const auto &part : parts)
        add(out, part);
    le16(&out[3], static_cast<unsigned>(out.size() - 1));
    return out;
}

std::vector<Bytes> seeds() {
    const Bytes association{8, 11, 0, 2, 3, 1, 1, 0}, companion{6, 0x30, 15, 0, 0, 0};
    const Bytes bulk_in = endpoint(0x81, 2, 512, 0), bulk_out = endpoint(2, 2, 512, 0);
    const Bytes storage = interface(0, 8, 6, 0x50);
    return {
        config(3, {interface(0, 3, 1, 1), hid(65), endpoint(0x81, 3, 8, 10), interface(1, 3, 1, 2), hid(148),
                   endpoint(2, 3, 8, 10), endpoint(0x82, 3, 8, 1)}),
        config(1, {association, interface(0, 3, 1, 1), hid(65), endpoint(0x81, 3, 8, 10),
                   interface(1, 3, 0, 0), hid(300), endpoint(0x82, 3, 64, 1), storage, bulk_in, bulk_out}),
        config(3, {storage, bulk_in, bulk_out}),
        config(3, {storage, endpoint(0x81, 2, 1024, 0), companion, endpoint(2, 2, 1024, 0), companion,
                   interface(0, 8, 6, 0x62), endpoint(0x83, 2, 1024, 0), companion}),
        config(3, {storage, bulk_in, {2, 0x30}}),
        config(3, {interface(0, 9, 0, 0), endpoint(0x81, 3, 1, 12)}),
        /* Descriptors that name endpoint 0, which no device may have. */
        config(3, {interface(0, 3, 1, 1), hid(65), endpoint(0x80, 3, 8, 10), endpoint(0x90, 3, 8, 10),
                   interface(1, 8, 6, 0x50), endpoint(0x80, 2, 512, 0), companion, endpoint(0x10, 2, 512, 0),
                   companion}),
    };
}

} // namespace
