/* The Wi-Fi receive parsers (cyw43455_*.hpp), with frames changed at random; see changed_frames.hpp. */

#include "changed_frames.hpp"
#include "cyw43455_station.hpp"

#include <initializer_list>

using namespace malum::wifi_native;

namespace {

enum : unsigned {
    kScanResult = 1,
    kAuthRequest = 2,
    kAuthFrame = 4,
    kEapol = 8,
    kDhcp = 16,
    kAggregate = 32
};
const unsigned kAllReached = 63;

constexpr uint16_t kScanId = 0x1234;
constexpr uint8_t kPeer[6] = {2, 4, 6, 8, 10, 12};
constexpr uint8_t kName[] = {'m', 'a', 'l', 'u', 'm'};

void touch(ByteView view) {
    touch(view.bytes, view.count);
}

void elements(ByteView ies) {
    touch(ies);
    (void)valid_ies(ies);
    for (const uint8_t id : {uint8_t(48), uint8_t(244)}) {
        const auto element = find_ie(ies, id);
        touch(element);
        for (const bool sae : {false, true})
            (void)rsn_personal(element, sae);
    }
}

void bss(ByteView record) {
    ScanBss out{};
    if (!parse_bss_info(record, out)) return;
    touch(out.ssid);
    elements(out.information_elements);
}

void scan(ByteView payload) {
    ScanBss out{};
    if (!parse_scan_bss(payload, kScanId, out)) return;
    touch(out.ssid);
    elements(out.information_elements);
    g_reached |= kScanResult;
}

void sae(ByteView payload) {
    if (parse_sae_request(payload, {kName, sizeof(kName)}, kPeer) != SaeRequest::Invalid)
        g_reached |= kAuthRequest;
    const auto body = sae_event_body(payload);
    touch(body);
    if (body.count) g_reached |= kAuthFrame;
}

void data(ByteView frame) {
    if (eapol_frame(frame)) g_reached |= kEapol;
    if (dhcp_frame(frame)) g_reached |= kDhcp;
}

void body(ByteView frame) {
    BdcFrame bdc{};
    if (!parse_bdc(frame, bdc)) return;
    touch(bdc.ethernet);
    data(bdc.ethernet);
    FirmwareEvent event{};
    if (!parse_firmware_event(bdc.ethernet, event)) return;
    touch(event.payload);
    touch(event.peer, 6);
    scan(event.payload);
    sae(event.payload);
}

void packet(ByteView frame) {
    SdpcmHeader header{};
    if (parse_sdpcm_header(frame.bytes, frame.count, header) && header.size <= frame.count)
        body({frame.bytes + header.offset, static_cast<size_t>(header.size - header.offset)});
}

/* One byte with the number of segments, their lengths, then the aggregate itself. */
void glom(ByteView input) {
    if (!input.count) return;
    const size_t lengths = input.bytes[0];
    if (lengths > input.count - 1) return;
    SdpcmGlom list{};
    if (!parse_sdpcm_glom_descriptor(input.bytes + 1, static_cast<unsigned>(lengths), list)) return;
    /* The driver reads whole blocks, so this many bytes are always there. */
    const auto buffer = std::make_unique<uint8_t[]>(list.bytes);
    const size_t have = input.count - 1 - lengths;
    std::memcpy(buffer.get(), input.bytes + 1 + lengths, have < list.bytes ? have : list.bytes);
    SdpcmHeader outer{};
    if (!validate_sdpcm_glom(buffer.get(), list, outer)) return;
    unsigned offset = outer.offset;
    for (unsigned i = 0; i < list.count; ++i) {
        const unsigned segment = list.segments[i] - (i ? 0u : outer.offset);
        SdpcmHeader frame{};
        EXPECT(sdpcm_glom_subframe(buffer.get(), offset, segment, frame));
        body({buffer.get() + offset + frame.offset, static_cast<size_t>(frame.size - frame.offset)});
        offset += segment;
    }
    g_reached |= kAggregate;
}

void run(const uint8_t *input, size_t size) {
    if (!size) return;
    const ByteView rest{input + 1, size - 1};
    switch (input[0] & 7u) {
    case 0:
        return packet(rest);
    case 1:
        return glom(rest);
    case 2:
        return body(rest);
    case 3:
        return scan(rest);
    case 4:
        return bss(rest);
    case 5:
        return elements(rest);
    case 6:
        return data(rest);
    default:
        return sae(rest);
    }
}

Bytes tagged(uint8_t kind, const Bytes &frame) {
    Bytes out{kind};
    add(out, frame);
    return out;
}

Bytes sdpcm(unsigned channel, const Bytes &payload, unsigned extra = 0) {
    Bytes out(12 + extra);
    add(out, payload);
    le16(out.data(), static_cast<unsigned>(out.size()));
    le16(out.data() + 2, ~static_cast<unsigned>(out.size()) & 0xffffu);
    out[5] = uint8_t(channel);
    out[7] = uint8_t(12 + extra);
    out[9] = 9;
    return out;
}

Bytes bdc(const Bytes &ethernet) {
    Bytes out{0x20, 0, 0, 0};
    add(out, ethernet);
    return out;
}

Bytes event(uint8_t type, const Bytes &payload) {
    Bytes out(72);
    be16(&out[12], 0x886c);
    be16(&out[14], 0x8001);
    out[20] = 0x10;
    out[21] = 0x18;
    be16(&out[22], 1);
    out[31] = type;
    out[35] = 8;
    be16(&out[46], static_cast<unsigned>(payload.size()));
    std::memcpy(&out[48], kPeer, 6);
    add(out, payload);
    return out;
}

std::vector<Bytes> seeds() {
    const Bytes wpa2{48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    const Bytes wpa3{48, 26, 1, 0,    0,    0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
                     1,  0,  0, 0x0f, 0xac, 8,    0xc0, 0, 0, 0, 0, 0x0f, 0xac, 6};
    Bytes ies{0, 5, 'm', 'a', 'l', 'u', 'm'};
    add(ies, wpa2);
    add(ies, wpa3);
    add(ies, {244, 1, 0x20});
    Bytes record(128);
    add(record, ies);
    le32(&record[0], 109);
    le32(&record[4], static_cast<uint32_t>(record.size()));
    std::memcpy(&record[8], kPeer, 6);
    record[14] = 100;
    record[18] = sizeof(kName);
    std::memcpy(&record[19], kName, sizeof(kName));
    le16(&record[72], 0x1006);
    record[78] = 0xc8, record[79] = 0xff;
    record[88] = 6;
    le16(&record[116], 128);
    le32(&record[120], static_cast<uint32_t>(ies.size()));
    Bytes result(12);
    add(result, record);
    le32(&result[0], static_cast<uint32_t>(result.size()));
    le16(&result[8], kScanId);
    le16(&result[10], 1);
    Bytes auth(60);
    std::memcpy(&auth[2], kPeer, 6);
    le32(&auth[8], sizeof(kName));
    std::memcpy(&auth[12], kName, sizeof(kName));
    Bytes commit(16 + 24 + 104);
    commit[16] = 0xb0;
    commit[40] = 3;
    Bytes eapol(14 + 4 + 95);
    be16(&eapol[12], 0x888e);
    eapol[14] = 2, eapol[15] = 3;
    be16(&eapol[16], 95);
    Bytes dhcp(14 + 24 + 8 + 16);
    be16(&dhcp[12], 0x0800);
    dhcp[14] = 0x46, dhcp[23] = 17;
    be16(&dhcp[16], 48);
    be16(&dhcp[38], 67);
    be16(&dhcp[40], 68);

    std::vector<Bytes> out{
        tagged(0, sdpcm(1, bdc(event(69, result)))),
        tagged(0, sdpcm(1, bdc(event(187, auth)), 2)),
        tagged(0, sdpcm(2, bdc(eapol))),
        tagged(2, bdc(event(188, commit))),
        tagged(3, result),
        tagged(4, record),
        tagged(5, ies),
        tagged(5, wpa2),
        tagged(5, wpa3),
        tagged(6, eapol),
        tagged(6, dhcp),
        tagged(7, auth),
        tagged(7, commit),
    };
    /* Right at a limit: one PMKID, the longest SAE body and one byte more, elements that begin inside the fixed
     * part of the record. */
    Bytes pmkid = wpa3;
    pmkid[1] = 26 + 16;
    pmkid[22] = 1;
    pmkid.insert(pmkid.begin() + 24, 16, uint8_t(0xaa));
    out.push_back(tagged(5, pmkid));
    commit.resize(16 + 24 + 512);
    out.push_back(tagged(7, commit));
    commit.push_back(0);
    out.push_back(tagged(7, commit));
    le16(&record[116], 126);
    le32(&record[120], static_cast<uint32_t>(ies.size() + 2));
    out.push_back(tagged(4, record));

    /* An aggregate of a scan result, a data frame and an event. */
    Bytes lengths, frames(12);
    for (const Bytes &frame :
         {sdpcm(1, bdc(event(69, result))), sdpcm(2, bdc(dhcp)), sdpcm(1, bdc(event(187, auth)))}) {
        const unsigned size = static_cast<unsigned>(frame.size()) + (lengths.empty() ? 12u : 0u);
        lengths.push_back(uint8_t(size));
        lengths.push_back(uint8_t(size >> 8));
        add(frames, frame);
    }
    le16(&frames[0], static_cast<unsigned>(frames.size()));
    le16(&frames[2], ~static_cast<unsigned>(frames.size()) & 0xffffu);
    frames[5] = 3;
    frames[7] = 12;
    Bytes aggregate{1, uint8_t(lengths.size())};
    add(aggregate, lengths);
    add(aggregate, frames);
    out.push_back(aggregate);
    return out;
}

} // namespace
