#pragma once
/* The common part of the *_fuzz.cpp programs, which feed changed and random input to code that reads bytes from outside,
 * for AddressSanitizer. Each of them defines run(), seeds() and kAllReached.
 *
 * `PROGRAM ROUNDS` changes well-formed input at random from a fixed seed, `PROGRAM seeds DIR` writes the well-formed
 * input as a corpus, and `PROGRAM replay FILE...` runs saved inputs. Built with -DLIBFUZZER -fsanitize=fuzzer each one
 * is a libFuzzer target. */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;

namespace {

/* What the well-formed input has to get to, one bit each, so that the test cannot quietly stop at the first check. */
[[maybe_unused]] unsigned g_reached;

#define EXPECT(x)                                                                                            \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

/* Reads every byte a parser handed out. */
[[maybe_unused]] void touch(const uint8_t *bytes, size_t count) {
    static volatile uint8_t sum;
    for (size_t i = 0; i < count; ++i)
        sum = static_cast<uint8_t>(sum + bytes[i]);
}

/* A copy of the exact size, so that AddressSanitizer sees every byte read past the end. */
std::unique_ptr<uint8_t[]> exact(const uint8_t *bytes, size_t count) {
    auto copy = std::make_unique<uint8_t[]>(count);
    if (count) std::memcpy(copy.get(), bytes, count);
    return copy;
}

[[maybe_unused]] void le16(uint8_t *p, unsigned v) {
    p[0] = uint8_t(v), p[1] = uint8_t(v >> 8);
}
[[maybe_unused]] void le32(uint8_t *p, uint32_t v) {
    le16(p, v & 0xffffu), le16(p + 2, v >> 16);
}
[[maybe_unused]] void be16(uint8_t *p, unsigned v) {
    p[0] = uint8_t(v >> 8), p[1] = uint8_t(v);
}
[[maybe_unused]] void add(Bytes &to, const Bytes &more) {
    to.insert(to.end(), more.begin(), more.end());
}

void run(const uint8_t *input, size_t size);
[[maybe_unused]] std::vector<Bytes> seeds();
extern const unsigned kAllReached;

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *input, size_t size) {
    run(exact(input, size).get(), size);
    return 0;
}

#if !defined(LIBFUZZER)
namespace {

struct Random {
    uint64_t state = 0x9e3779b97f4a7c15ull;
    uint32_t operator()(size_t below) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        return static_cast<uint32_t>((state >> 16) % below);
    }
};

} // namespace

int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    const auto frames = seeds();
    for (const auto &frame : frames)
        LLVMFuzzerTestOneInput(frame.data(), frame.size());
    if (g_reached != kAllReached) {
        std::fprintf(stderr, "FAIL: the unchanged input reached %#x of %#x\n", g_reached, kAllReached);
        return 1;
    }
    if (mode == "seeds" && argc == 3) {
        for (size_t i = 0; i < frames.size(); ++i)
            std::ofstream(std::string(argv[2]) + "/seed" + std::to_string(i), std::ios::binary)
                .write(reinterpret_cast<const char *>(frames[i].data()),
                       static_cast<std::streamsize>(frames[i].size()));
        return 0;
    }
    if (mode == "replay") {
        for (int i = 2; i < argc; ++i) {
            std::ifstream file(argv[i], std::ios::binary);
            const Bytes input((std::istreambuf_iterator<char>(file)), {});
            LLVMFuzzerTestOneInput(input.data(), input.size());
        }
        std::printf("PASS: %d inputs\n", argc - 2);
        return 0;
    }
    Random random;
    const long rounds = std::strtol(mode.c_str(), nullptr, 10);
    constexpr uint8_t kEdges[] = {0, 1, 2, 4, 8, 12, 0x20, 0x7f, 0x80, 0xff};
    for (long i = 0; i < rounds; ++i) {
        Bytes input = frames[random(frames.size())];
        for (uint32_t changes = 1 + random(3); changes; --changes) {
            uint8_t &byte = input[1 + random(input.size() - 1)];
            byte = random(2) ? kEdges[random(sizeof(kEdges))] : static_cast<uint8_t>(random(256));
        }
        if (!random(4)) input.resize(1 + random(input.size()));
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::printf("PASS: %ld rounds\n", rounds);
    return 0;
}
#endif
