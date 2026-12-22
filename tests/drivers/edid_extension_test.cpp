// SPDX-License-Identifier: MIT
#include "edid_extension.hpp"

#include <cassert>
#include <cstring>
#include <vector>

namespace {

void counts() {
    uint8_t base[128] = {}, extension[128] = {};
    assert(edid::block_count(base, nullptr) == 1);
    base[126] = 1;
    assert(edid::block_count(base, extension) == 2);
    assert(edid::block_count(base, nullptr) == 2);

    // One extension for old readers, two in truth.
    const uint8_t announced[] = {0x02, 0x03, 0x4f, 0xf1, 0xe2, 0x78, 0x02};
    std::memcpy(extension, announced, sizeof announced);
    assert(edid::block_count(base, extension) == 3);
    assert(edid::block_count(base, nullptr) == 2);
    extension[6] = 200;
    assert(edid::block_count(base, extension) == edid::max_blocks);
    extension[6] = 0;
    assert(edid::block_count(base, extension) == 2);
    extension[6] = 2;
    base[126] = 0;
    assert(edid::block_count(base, extension) == 1);
    base[126] = 1;

    // Something else in its place.
    for (unsigned at : {0u, 2u, 4u, 5u}) {
        uint8_t other[128];
        std::memcpy(other, extension, sizeof other);
        other[at] = 0;
        assert(edid::block_count(base, other) == 2);
    }
    base[126] = 255;
    assert(edid::block_count(base, nullptr) == edid::max_blocks);
}

struct Result {
    edid::NativeSize native{};
    std::vector<edid::ExtensionTiming> timings;
};

Result read(const std::vector<uint8_t> &bytes) {
    // The exact size lets the address sanitizer notice a read past the block.
    std::vector<uint8_t> block(edid::block_size);
    std::memcpy(block.data(), bytes.data(), bytes.size());
    Result out;
    edid::read_display_id(block.data(), out.native, [&](const auto &t) { out.timings.push_back(t); });
    return out;
}

// 3440x1440 at 59.97 Hz: 319.75 MHz, 160 and 41 blanking.
std::vector<uint8_t> timing(uint32_t clock, uint8_t options) {
    const uint32_t c = clock - 1;
    return {uint8_t(c),
            uint8_t(c >> 8),
            uint8_t(c >> 16),
            options,
            0x6f,
            0x0d,
            0x9f,
            0x00,
            0x2f,
            0x80,
            0x1f,
            0x00,
            0x9f,
            0x05,
            0x28,
            0x00,
            0x02,
            0x00,
            0x09,
            0x00};
}

std::vector<uint8_t> section(uint8_t version, std::vector<std::vector<uint8_t>> blocks) {
    std::vector<uint8_t> out{0x70, version, 0, 0, 0};
    for (auto &b : blocks)
        out.insert(out.end(), b.begin(), b.end());
    out[2] = uint8_t(out.size() - 5);
    return out;
}

std::vector<uint8_t> with_header(uint8_t tag, std::vector<uint8_t> data) {
    data.insert(data.begin(), {tag, 0, uint8_t(data.size())});
    return data;
}

const std::vector<uint8_t> size{0x4a, 0x24, 0x50, 0x0f, 0x00, 0x14, 0x70, 0x08, 0, 0, 0, 0};

void display_id() {
    for (const bool second : {false, true}) {
        const uint8_t version = second ? 0x20 : 0x13;
        const uint32_t clock = second ? 319750 : 31975;
        const auto out = read(section(
            version, {
                         with_header(second ? 0x21 : 0x01, size), with_header(0x7f, {1, 2, 3}),
                         with_header(second ? 0x22 : 0x03, timing(clock, 0x80)),
                         with_header(second ? 0x03 : 0x22, timing(clock, 0x80)), // the other version's tag
                     }));
        assert(out.native.width == 5120 && out.native.height == 2160);
        assert(out.timings.size() == 1);
        const auto &t = out.timings[0];
        assert(t.clock_khz == 319750 && t.preferred && t.h_positive && !t.v_positive);
        assert(t.width == 3440 && t.h_blank == 160 && t.h_front == 48 && t.h_sync == 32);
        assert(t.height == 1440 && t.v_blank == 41 && t.v_front == 3 && t.v_sync == 10);
    }

    auto two = timing(31975, 0);
    const auto interlaced = timing(31975, 0x10);
    two.insert(two.end(), interlaced.begin(), interlaced.end());
    two.push_back(9); // an incomplete one
    const auto out = read(section(0x13, {with_header(0x03, two)}));
    assert(out.timings.size() == 1 && !out.timings[0].preferred && out.native.width == 0);
}

void damaged() {
    auto other = section(0x13, {with_header(0x01, size)});
    other[0] = 0x02;
    assert(read(other).native.width == 0);

    // Each of these stops at the end of its section, or of the block.
    auto shorter = section(0x13, {with_header(0x01, size)});
    shorter[2] -= 1;
    assert(read(shorter).native.width == 0);
    const auto padded = section(0x13, {{0, 0, 0}, with_header(0x01, size)});
    assert(read(padded).native.width == 0);
    for (unsigned length = 0; length < 256; ++length) {
        for (unsigned tag : {0x01u, 0x03u, 0x21u, 0x22u}) {
            for (unsigned version : {0x13u, 0x20u}) {
                std::vector<uint8_t> block(edid::block_size, 0xff);
                block[0] = 0x70;
                block[1] = uint8_t(version);
                block[2] = uint8_t(length);
                block[5] = uint8_t(tag);
                block[7] = uint8_t(length);
                (void)read(block);
            }
        }
    }
}

} // namespace

int main() {
    counts();
    display_id();
    damaged();
}
