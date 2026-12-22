/* The Bluetooth serial stream in both directions (bt_h4.hpp, bt_hci.hpp), changed at random; see changed_frames.hpp. */

#include "changed_frames.hpp"
#include "bt_h4.hpp"
#include "bt_hci.hpp"

using namespace malum::bt;

namespace {

enum : unsigned { kRouted = 1, kRefused = 2, kHardware = 4, kChipQuery = 8, kLooped = 16, kLost = 32 };
const unsigned kAllReached = 63;
constexpr uint16_t kAclSize = 8;

/* Flags, the number of bytes macOS sends, those bytes, then what the chip sends. */
void run(const uint8_t *input, size_t size) {
    if (size < 2) return;
    const uint8_t *end = input + size, *p = input + 2;
    const uint8_t *chip = p + (input[1] < size - 2 ? input[1] : size - 2);

    H4Commands sent{};
    ScoRoute route{};
    route.open();
    route.keep = input[0] & 1u;
    for (; p < chip; ++p)
        if (sent.completes(*p)) route.host_command(sent.opcode);

    H4Receive receive{};
    ChipReports reports{};
    auto journal = std::make_unique<LinkJournal>();
    auto loop = std::make_unique<LoopbackTest>();
    loop->begin(kAclSize, 2, 4);
    const auto write = [](const uint8_t *bytes, unsigned count) {
        EXPECT(count && count <= sizeof(H4Receive::packet));
        touch(bytes, count);
    };
    for (; p < end; ++p) {
        receive.receive(*p, reports, write, [&](const uint8_t *bytes, unsigned count) {
            const auto event = exact(bytes, count);
            journal->note(event.get(), count);
            if (bytes[1] != hci::kEventComplete) return true;
            const auto next =
                route.command_complete(event.get(), count, [&](const uint8_t *command, uint32_t n) {
                    touch(command, n);
                    return sent.between();
                });
            if (next == ScoRoute::Next::Swallow) {
                write(route.held, route.held_size);
                g_reached |= kRouted;
            }
            return next == ScoRoute::Next::Deliver;
        });
        loop->receive(*p);
        uint8_t packet[LoopbackTest::kMaxPacket];
        while (const uint32_t count = loop->next(packet))
            touch(packet, count);
        EXPECT(loop->in_flight <= loop->acl_slots);
    }
    EXPECT(journal->used <= LinkJournal::kSlots && route.held_size <= sizeof(route.held));
    if (journal->used) g_reached |= kRefused;
    if (journal->hardware_errors) g_reached |= kHardware;
    if (journal->link_timeouts && journal->overflows) g_reached |= kLost;
    if (reports.replies > reports.substituted) g_reached |= kChipQuery;
    if (loop->done() && !loop->refused && !loop->wrong) g_reached |= kLooped;
}

Bytes command(uint16_t opcode, const Bytes &parameters = {}) {
    Bytes out{1, uint8_t(opcode), uint8_t(opcode >> 8), uint8_t(parameters.size())};
    add(out, parameters);
    return out;
}

Bytes event(uint8_t code, const Bytes &parameters) {
    Bytes out{4, code, uint8_t(parameters.size())};
    add(out, parameters);
    return out;
}

Bytes complete(uint16_t opcode, const Bytes &answer) {
    Bytes parameters{1, uint8_t(opcode), uint8_t(opcode >> 8)};
    add(parameters, answer);
    return event(hci::kEventComplete, parameters);
}

Bytes stream(uint8_t flags, const std::vector<Bytes> &host, const std::vector<Bytes> &chip) {
    Bytes out{flags, 0};
    for (const auto &part : host)
        add(out, part);
    out[1] = uint8_t(out.size() - 2);
    for (const auto &part : chip)
        add(out, part);
    return out;
}

std::vector<Bytes> seeds() {
    const Bytes acl{2, 0x0b, 0x20, 4, 0, 1, 2, 3, 4}, sco{3, 0x0c, 0, 3, 1, 2, 3};
    std::vector<Bytes> loop{event(3, {0, 0x0b, 0, 1, 2, 3, 4, 5, 6, 1, 0}),
                            complete(hci::kWriteLoopbackMode, {0})};
    for (uint32_t i = 0; i < 4; ++i) {
        Bytes packet{2, 0x0b, 0x20, kAclSize, 0};
        for (uint32_t j = 0; j < kAclSize; ++j)
            packet.push_back(LoopbackTest::pattern(i, j));
        loop.push_back(packet);
        loop.push_back(event(0x13, {1, 0x0b, 0, 1, 0}));
    }
    std::vector<Bytes> refused; /* more than the journal has room for */
    for (uint16_t i = 0; i < LinkJournal::kSlots + 4; ++i)
        refused.push_back(complete(uint16_t(0x0c10 + i), {1}));
    Bytes large(5 + 1200); /* more than the loopback test sends */
    large[0] = 2, large[1] = 0x0b;
    le16(&large[3], 1200);
    for (uint32_t i = 0; i < 1200; ++i)
        large[5 + i] = LoopbackTest::pattern(0, i);
    return {
        stream(0, {}, refused),
        stream(0, {}, {large, event(hci::kEventHardwareError, {})}),
        stream(1, {command(hci::kReset)}, {complete(hci::kReset, Bytes(20))}),
        stream(1, {command(hci::kReset)}, {complete(hci::kReset, {0}), complete(hci::kWriteScoRoute, {0})}),
        stream(1, {acl, sco, command(hci::kWriteScoRoute, {0, 1, 2, 3, 4}), command(hci::kReset)},
               {complete(hci::kReset, {0}), acl, sco}),
        stream(0, {command(0xfc79)}, {complete(0xfc79, {0, 0x55, 1, 2, 3}), complete(0xfc79, {1})}),
        stream(0, {command(0x0405, Bytes(13))},
               {event(hci::kEventStatus, {0x0c, 1, 5, 4}), complete(0x1009, {0x11}), event(0xff, Bytes(40)),
                event(hci::kEventHardwareError, {3}), event(hci::kEventOverflow, {1}),
                event(hci::kEventDisconnected, {0, 0x0b, 0, 8}), complete(0x1002, Bytes(252))}),
        stream(0, {}, loop),
    };
}

} // namespace
