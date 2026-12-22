/* The WPA2 and WPA3 key handshake (wifi_native_wpa2.cpp), changed at random; see changed_frames.hpp.
 *
 * A changed message would only ever fail the check of its MIC. So this plays an access point that knows the password:
 * the input holds the messages with their key data in the clear, and each is encrypted and signed after the change. */

#include "changed_frames.hpp"
#include "wifi_native_sae.hpp"
#include "wifi_native_wpa2.hpp"

using namespace malum::wifi_native;
using namespace malum::wifi_native::native;
using Action = Wpa2Supplicant::Action;

namespace {

enum : unsigned { kWpa2Keys = 1, kWpa3Keys = 2, kIgtk = 4, kRekeyed = 8, kBadMic = 16 };
const unsigned kAllReached = 31;

enum : uint8_t { kSign = 1, kWrap = 2 }; /* what the access point does to a message before it sends it */

constexpr uint8_t kPmk[32] = {1, 2, 3}, kAp[6] = {2, 4, 6, 8, 10, 12}, kOwn[6] = {2, 8, 1, 2, 3, 4};
const Bytes kRsn2{48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
const Bytes kRsn3{48, 26, 1, 0,    0,    0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
                  1,  0,  0, 0x0f, 0xac, 8,    0xc0, 0, 0, 0, 0, 0x0f, 0xac, 6};
const Bytes kRsnxe{244, 1, 0x20};

struct AccessPoint {
    bool sae;
    uint8_t ptk[48]{}; /* KCK, KEK, TK */

    void derive(const uint8_t *anonce, const uint8_t *snonce) {
        if (!sae) return Wpa2Supplicant::derive_ptk(kPmk, kAp, kOwn, anonce, snonce, ptk);
        uint8_t context[76];
        const bool ap_first = std::memcmp(kAp, kOwn, 6) < 0, a_first = std::memcmp(anonce, snonce, 32) < 0;
        std::memcpy(context, ap_first ? kAp : kOwn, 6);
        std::memcpy(context + 6, ap_first ? kOwn : kAp, 6);
        std::memcpy(context + 12, a_first ? anonce : snonce, 32);
        std::memcpy(context + 44, a_first ? snonce : anonce, 32);
        kdf_sha256(kPmk, "Pairwise key expansion", context, sizeof(context), ptk, 384);
    }

    /* RFC 3394, in place: the frame grows by eight bytes. Lengths that don't fit are sent as they are. */
    void wrap(Bytes &frame) const {
        if (frame.size() < 113) return;
        const size_t length = frame[111] << 8 | frame[112];
        if (length < 16 || length % 8 || 113 + length > frame.size()) return;
        Bytes data(8, 0xa6);
        data.insert(data.end(), &frame[113], &frame[113] + length);
        for (size_t step = 0, n = length / 8; step < 6 * n; ++step) {
            uint8_t block[16], *r = &data[8 + step % n * 8];
            std::memcpy(block, data.data(), 8);
            std::memcpy(block + 8, r, 8);
            aes128_encrypt_block(ptk + 16, block, block);
            std::memcpy(data.data(), block, 8);
            data[7] ^= uint8_t(step + 1), data[6] ^= uint8_t((step + 1) >> 8);
            std::memcpy(r, block + 8, 8);
        }
        frame.insert(frame.begin() + 113, 8, 0);
        std::memcpy(&frame[113], data.data(), data.size());
        be16(&frame[111], static_cast<unsigned>(length + 8));
        be16(&frame[16], (frame[16] << 8 | frame[17]) + 8u);
    }

    void sign(Bytes &frame) const {
        if (frame.size() < 113) return;
        const size_t length = 4 + (frame[16] << 8 | frame[17]);
        if (14 + length > frame.size()) return;
        std::memset(&frame[95], 0, 16);
        uint8_t mic[20];
        if (sae)
            Wpa2Supplicant::aes_cmac(ptk, &frame[14], length, mic);
        else
            Wpa2Supplicant::hmac_sha1(ptk, 16, &frame[14], length, mic);
        std::memcpy(&frame[95], mic, 16);
    }
};

/* Bit 0 of the first byte asks for WPA3. Then for each message: what to do to it, its length, the message. */
void run(const uint8_t *input, size_t size) {
    if (!size) return;
    AccessPoint ap{(input[0] & 1u) != 0};
    const auto supplicant = std::make_unique<Wpa2Supplicant>();
    if (ap.sae) {
        StationBss peer{};
        std::memcpy(peer.bssid, kAp, 6);
        std::memcpy(peer.rsn, kRsn3.data(), kRsn3.size());
        std::memcpy(peer.rsnxe, kRsnxe.data(), kRsnxe.size());
        peer.rsn_bytes = static_cast<uint16_t>(kRsn3.size());
        peer.rsnxe_bytes = static_cast<uint8_t>(kRsnxe.size());
        EXPECT(supplicant->arm_sae(kPmk, peer, kOwn, {kRsn3.data(), kRsn3.size()}, 5));
    } else {
        EXPECT(supplicant->arm(kPmk, kAp, kOwn, {kRsn2.data(), kRsn2.size()}, 5));
    }
    for (size_t at = 1; at + 3 <= size;) {
        const uint8_t how = input[at];
        size_t length = input[at + 1] | (input[at + 2] & 3u) << 8;
        at += 3;
        if (length > size - at) length = size - at;
        Bytes message(input + at, input + at + length);
        at += length;
        if (how & kWrap) ap.wrap(message);
        if (how & kSign) ap.sign(message);
        const auto frame = exact(message.data(), message.size());
        const auto result = std::make_unique<Wpa2Supplicant::Result>();
        supplicant->process_eapol({frame.get(), message.size()}, aes128_decrypt_block, *result);
        EXPECT(result->reply_len <= sizeof(result->reply));
        if (result->action == Action::MicMismatch) g_reached |= kBadMic;
        if (result->action == Action::None || result->action == Action::MicMismatch) continue;
        EXPECT(result->reply_len >= 113);
        EXPECT(result->gtk_index <= 3 && (result->igtk_index == 4 || result->igtk_index == 5));
        const auto pending = std::make_unique<PendingEapolReply>();
        EXPECT(stage_pending_eapol(*pending, *result) && pending->frame_len == result->reply_len);
        if (result->action == Action::SendM2) {
            ap.derive(&message[31], &result->reply[31]);
        } else if (result->action == Action::InstallPtkGtkAndSendM4) {
            EXPECT(!std::memcmp(result->tk, ap.ptk + 32, 16));
            if (result->have_gtk) g_reached |= ap.sae ? kWpa3Keys : kWpa2Keys;
            if (result->have_igtk) g_reached |= kIgtk;
        } else {
            EXPECT(result->have_gtk && supplicant->ptk_installed());
            g_reached |= kRekeyed;
        }
    }
}

Bytes message(uint8_t how, uint16_t info, uint8_t replay, Bytes key_data) {
    while (how & kWrap &&
           (key_data.size() < 16 || key_data.size() % 8)) /* 802.11 §12.7.2: 0xdd, then zeros */
        key_data.push_back(key_data.size() % 8 || key_data.size() < 16 ? 0 : 0xdd);
    Bytes frame(113);
    std::memcpy(&frame[0], kOwn, 6);
    std::memcpy(&frame[6], kAp, 6);
    be16(&frame[12], 0x888e);
    frame[14] = 2, frame[15] = 3, frame[18] = 2;
    be16(&frame[16], static_cast<unsigned>(95 + key_data.size()));
    be16(&frame[19], info);
    frame[22] = 16, frame[30] = replay, frame[31] = 0x5a;
    be16(&frame[111], static_cast<unsigned>(key_data.size()));
    add(frame, key_data);
    Bytes out{how, uint8_t(frame.size()), uint8_t(frame.size() >> 8)};
    add(out, frame);
    return out;
}

Bytes handshake(bool sae, const Bytes &group_keys, const Bytes &next_keys, uint8_t sign3 = kSign) {
    const uint16_t version = sae ? 0 : 2;
    Bytes data = sae ? kRsn3 : kRsn2;
    if (sae) add(data, kRsnxe);
    add(data, group_keys);
    Bytes out{sae};
    add(out, message(0, 0x0088 | version, 1, {}));
    add(out, message(sign3 | kWrap, 0x13c8 | version, 2, data));
    add(out, message(kSign | kWrap, 0x1380 | version, 3, next_keys));
    return out;
}

std::vector<Bytes> seeds() {
    Bytes gtk{0xdd, 22, 0, 0x0f, 0xac, 1, 1, 0}, igtk{0xdd, 28, 0, 0x0f, 0xac, 9, 4, 0, 1, 0, 0, 0, 0, 0};
    gtk.resize(24, 0x77);
    igtk.resize(30, 0x66);
    Bytes both = gtk;
    add(both, igtk);
    Bytes long_data = both;
    while (long_data.size() < 160)
        add(long_data, {0xdd, 6, 0, 0x0f, 0xac, 4, 0, 0});
    std::vector<Bytes> out{handshake(false, gtk, gtk), handshake(true, both, both),
                           handshake(false, long_data, gtk), handshake(false, gtk, gtk, 0)};
    /* Around the most key data that fits the driver's buffer, and a message longer than the one for the MIC. */
    for (const size_t bytes : {248u, 256u, 264u, 440u}) {
        Bytes padded = gtk;
        padded.resize(bytes - kRsn2.size());
        out.push_back(handshake(false, padded, padded));
    }
    return out;
}

} // namespace
