/* Host simulation of the network disk: the kext's client (netdisk_core.hpp) against the real server
 * program, with a fake network card between them that loses, repeats, delays and reorders frames.
 *
 *   netdisk_driver frames
 *   netdisk_driver run PORT LOG SEED OPS LOSS DUP DELAY   (chances in percent)
 *   netdisk_driver verify PORT LOG acked|flushed
 *   netdisk_driver speed PORT read|write
 *
 * Every sector holds its number and a version. LOG records what was submitted, acknowledged and
 * flushed, so a later `verify` can judge the disk after either side was killed. */

#include "netdisk_core.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace netdisk;

namespace {

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                          \
            std::fflush(stdout);                                                                             \
            std::_Exit(1);                                                                                   \
        }                                                                                                    \
    } while (0)

uint64_t now_us() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000u + uint64_t(t.tv_nsec) / 1000u;
}

constexpr uint8_t kSelfIp[4] = {192, 168, 77, 3}, kServerIp[4] = {192, 168, 77, 1};
constexpr uint8_t kSelfMac[6] = {2, 0, 0, 0, 0, 3}, kServerMac[6] = {2, 0, 0, 0, 0, 1};

using Frame = std::vector<uint8_t>;

/* The card, the cable and the PC's network stack (ARP, IP, UDP). */
struct Wire {
    int fd = -1;
    sockaddr_in to{};
    std::mt19937_64 rng{1};
    int loss = 0, dup = 0, delay = 0;
    uint32_t room = 1u << 30; /* tx() refuses once this many frames were queued */
    std::multimap<uint64_t, Frame> out, in;
    uint64_t sent = 0, lost = 0;

    bool chance(int percent) { return int(rng() % 100u) < percent; }
    void queue(std::multimap<uint64_t, Frame> &q, Frame f) {
        ++sent;
        if (chance(loss)) {
            ++lost;
            return;
        }
        const uint64_t now = now_us();
        if (chance(dup)) q.emplace(now + rng() % 300000u, f);
        q.emplace(now + (chance(delay) ? rng() % 30000u : 0u), std::move(f));
    }

    void to_pc(const Frame &f) {
        CHECK(f.size() >= 42 && f.size() <= 1514 && !std::memcmp(&f[6], kSelfMac, 6));
        if (f[13] == 6) { /* ARP request for the PC: answer it */
            CHECK(f.size() >= 60 && !std::memcmp(&f[28], kSelfIp, 4) && !std::memcmp(&f[38], kServerIp, 4));
            if (f[21] != 1) return;
            Frame a(60);
            std::memcpy(&a[0], kSelfMac, 6);
            std::memcpy(&a[6], kServerMac, 6);
            const uint8_t fixed[10] = {8, 6, 0, 1, 8, 0, 6, 4, 0, 2};
            std::memcpy(&a[12], fixed, 10);
            std::memcpy(&a[22], kServerMac, 6);
            std::memcpy(&a[28], kServerIp, 4);
            std::memcpy(&a[32], kSelfMac, 6);
            std::memcpy(&a[38], kSelfIp, 4);
            queue(in, a);
            return;
        }
        CHECK(!std::memcmp(&f[0], kServerMac, 6) && f[12] == 8 && f[13] == 0 && f[14] == 0x45);
        uint32_t sum = 0;
        for (int i = 14; i < 34; i += 2)
            sum += uint32_t(f[i] << 8 | f[i + 1]);
        while (sum >> 16)
            sum = (sum & 0xFFFF) + (sum >> 16);
        CHECK(sum == 0xFFFF);
        const size_t total = size_t(f[16] << 8 | f[17]), udp = size_t(f[38] << 8 | f[39]);
        CHECK(total == f.size() - 14 && udp == total - 20);
        (void)!sendto(fd, &f[42], udp - 8, 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
    }

    Frame from_pc(const uint8_t *data, size_t n) {
        Frame f(42 + n);
        std::memcpy(&f[0], kSelfMac, 6);
        std::memcpy(&f[6], kServerMac, 6);
        const uint32_t total = uint32_t(28 + n), udp = uint32_t(8 + n);
        const uint8_t head[12] = {8, 0, 0x45, 0, uint8_t(total >> 8), uint8_t(total), 0, 0, 0, 0, 64, 17};
        std::memcpy(&f[12], head, 12);
        std::memcpy(&f[26], kServerIp, 4);
        std::memcpy(&f[30], kSelfIp, 4);
        const uint8_t ports[6] = {kPort >> 8,   kPort & 0xFF,      kPort >> 8,
                                  kPort & 0xFF, uint8_t(udp >> 8), uint8_t(udp)};
        std::memcpy(&f[34], ports, 6);
        std::memcpy(&f[42], data, n);
        return f;
    }

    void connect(int port) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        int size = 8 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
        sockaddr_in me{};
        me.sin_family = AF_INET;
        me.sin_addr.s_addr = inet_addr("127.0.0.2");
        CHECK(bind(fd, reinterpret_cast<sockaddr *>(&me), sizeof(me)) == 0);
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = inet_addr("127.0.0.1");
        to.sin_port = htons(uint16_t(port));
    }
};

struct SimPort {
    Wire *wire;
    bool tx(const void *head, uint32_t head_len, const void *body, uint32_t body_len) {
        if (wire->out.size() >= wire->room) return false;
        Frame f(head_len + body_len);
        std::memcpy(f.data(), head, head_len);
        if (body_len) std::memcpy(f.data() + head_len, body, body_len);
        wire->queue(wire->out, std::move(f));
        return true;
    }
    void kick() {}
    void copy(void *d, const void *s, uint32_t n) { std::memcpy(d, s, n); }
};

struct Sim {
    Wire wire;
    Client<SimPort> c{};
    std::vector<uint8_t> buffers = std::vector<uint8_t>(kSlots * kChunk);

    explicit Sim(uint64_t seed) {
        wire.rng.seed(seed);
        c.port.wire = &wire;
        std::memcpy(c.self.mac, kSelfMac, 6);
        std::memcpy(c.self.ip, kSelfIp, 4);
        std::memcpy(c.server.ip, kServerIp, 4);
        c.session = uint32_t(wire.rng()) | 1u;
        c.hello_id = 1;
        for (uint32_t i = 0; i < kSlots; ++i)
            c.slot[i].buf = &buffers[i * kChunk];
    }

    void deliver(const Frame &f) {
        CHECK(c.mine(f.data(), uint32_t(f.size())));
        c.receive(f.data(), uint32_t(f.size()), now_us());
    }

    /* Move frames for a moment. */
    void step() {
        const uint64_t due = c.service(now_us());
        uint64_t now = now_us(), next = due;
        while (!wire.out.empty() && wire.out.begin()->first <= now) {
            wire.to_pc(wire.out.begin()->second);
            wire.out.erase(wire.out.begin());
        }
        if (!wire.in.empty() && wire.in.begin()->first <= now) {
            while (!wire.in.empty() && wire.in.begin()->first <= now) {
                const Frame f = std::move(wire.in.begin()->second);
                wire.in.erase(wire.in.begin());
                deliver(f);
            }
            return; /* this may have finished a request: let the caller look before sleeping */
        }
        uint8_t data[2048];
        for (ssize_t n; (n = recv(wire.fd, data, sizeof(data), MSG_DONTWAIT)) > 0;)
            wire.queue(wire.in, wire.from_pc(data, size_t(n)));
        if (!wire.out.empty()) next = std::min(next, wire.out.begin()->first);
        if (!wire.in.empty()) next = std::min(next, wire.in.begin()->first);
        now = now_us();
        if (next <= now) return;
        pollfd p{wire.fd, POLLIN, 0};
        const uint64_t us = std::min<uint64_t>(next - now, 50000);
        const timespec wait{0, long(us * 1000)};
        ppoll(&p, 1, &wait, nullptr);
    }

    void attach() {
        while (!c.up) {
            step();
            CHECK(!c.dead);
        }
    }

    uint8_t wait(Slot &s) {
        while (s.state == Slot::Active)
            step();
        const uint8_t status = s.status;
        return status;
    }
    uint8_t once(Op op, uint64_t lba = 0, uint32_t bytes = 0, uint8_t *data = nullptr) {
        Slot *s = c.take();
        CHECK(s);
        if (op == kWrite) std::memcpy(s->buf, data, bytes);
        c.start(*s, op, lba, bytes, now_us());
        const uint8_t status = wait(*s);
        if (op == kRead && status == kOk) std::memcpy(data, s->buf, bytes);
        s->state = Slot::Free;
        return status;
    }
};

void fill(uint8_t *p, uint64_t lba, uint64_t version) {
    std::memset(p, 0, 512);
    if (!version) return;
    std::mt19937_64 r(lba * 1000003u + version);
    uint64_t w[64];
    for (uint64_t &x : w)
        x = r();
    w[0] = lba;
    w[1] = version;
    std::memcpy(p, w, 512);
}

uint64_t version_of(const uint8_t *p, uint64_t lba) {
    uint64_t w[2];
    std::memcpy(w, p, 16);
    uint8_t want[512];
    fill(want, lba, w[1]);
    if (std::memcmp(p, want, 512) != 0) {
        std::printf("sector %llu is garbage (says %llu/%llu)\n", (unsigned long long)lba,
                    (unsigned long long)w[0], (unsigned long long)w[1]);
        std::fflush(stdout);
        std::_Exit(1);
    }
    return w[1];
}

/* LOG lines: "s v lba n" submitted, "a v" acknowledged, "f k v" flush k submitted when all writes up to
 * the listed acknowledgements were done, "F k" flush acknowledged. */
int run(int argc, char **argv) {
    CHECK(argc == 9);
    Sim sim(std::strtoull(argv[4], nullptr, 0));
    const int ops = std::atoi(argv[5]);
    sim.wire.loss = std::atoi(argv[6]);
    sim.wire.dup = std::atoi(argv[7]);
    sim.wire.delay = std::atoi(argv[8]);
    sim.wire.connect(std::atoi(argv[2]));
    sim.wire.room = 64; /* a small transmit pool, so partly sent requests happen */
    FILE *log = std::fopen(argv[3], "w");
    CHECK(log);
    sim.attach();
    std::puts("ATTACHED");
    std::fflush(stdout);

    auto &rng = sim.wire.rng;
    const uint64_t span = std::min<uint64_t>(sim.c.disk.sectors, 4096); /* few sectors: many rewrites */
    std::vector<uint64_t> truth(span), busy(span);
    struct Pending {
        Slot *s;
        uint64_t version;
        std::string flush;
    };
    std::vector<Pending> pending;
    uint64_t version = 0, flushes = 0;
    int started = 0, finished = 0;
    while (finished < ops) {
        while (started < ops && pending.size() < kSlots) {
            const uint32_t n = 1u + uint32_t(rng() % 64u);
            const uint64_t lba = rng() % (span - n);
            const uint32_t kind = uint32_t(rng() % 20u);
            bool clash = false;
            for (uint32_t i = 0; i < n; ++i)
                clash |= busy[lba + i] != 0;
            if (kind && clash) break;
            Slot *s = sim.c.take();
            CHECK(s);
            Pending p{s, 0, {}};
            if (!kind) {
                std::fprintf(log, "f %llu\n", (unsigned long long)++flushes);
                p.version = flushes;
                sim.c.start(*s, kFlush, 0, 0, now_us());
            } else {
                for (uint32_t i = 0; i < n; ++i)
                    busy[lba + i] = 1;
                const bool write = kind < 13u;
                if (write) {
                    p.version = ++version;
                    std::fprintf(log, "s %llu %llu %u\n", (unsigned long long)version,
                                 (unsigned long long)lba, n);
                    std::fflush(log);
                    for (uint32_t i = 0; i < n; ++i)
                        fill(s->buf + i * 512u, lba + i, version);
                }
                sim.c.start(*s, write ? kWrite : kRead, lba, n * 512u, now_us());
            }
            pending.push_back(p);
            ++started;
        }
        sim.step();
        for (size_t k = 0; k < pending.size();) {
            Slot &s = *pending[k].s;
            if (s.state != Slot::Done) {
                ++k;
                continue;
            }
            if (s.status != kOk) {
                std::printf("ENDED status=%u dead=%u\n", s.status, sim.c.dead);
                std::fflush(stdout);
                std::fclose(log);
                return 3;
            }
            for (uint32_t i = 0; i < s.bytes / 512u; ++i) {
                const uint64_t lba = s.lba + i;
                busy[lba] = 0;
                if (s.op == kWrite)
                    truth[lba] = pending[k].version;
                else
                    CHECK(version_of(s.buf + i * 512u, lba) == truth[lba]);
            }
            if (s.op != kRead) {
                std::fprintf(log, "%c %llu\n", s.op == kWrite ? 'a' : 'F',
                             (unsigned long long)pending[k].version);
                std::fflush(log);
            }
            s.state = Slot::Free;
            pending.erase(pending.begin() + long(k));
            ++finished;
        }
    }
    CHECK(sim.once(kBye) == kOk);
    std::printf("DONE ops=%d frames=%llu lost=%llu resent=%u damaged=%u\n", ops,
                (unsigned long long)sim.wire.sent, (unsigned long long)sim.wire.lost, sim.c.resent,
                sim.c.bad_frames);
    std::fclose(log);
    return 0;
}

int verify(int argc, char **argv) {
    CHECK(argc == 5);
    const bool flushed_only = !std::strcmp(argv[4], "flushed");
    struct Write {
        uint64_t lba;
        uint32_t n;
        bool acked;
    };
    std::map<uint64_t, Write> writes;
    std::map<uint64_t, std::vector<uint64_t>> snapshot;
    std::map<uint64_t, uint64_t> least, most;
    auto promise = [&](uint64_t v) {
        for (uint32_t i = 0; i < writes[v].n; ++i)
            least[writes[v].lba + i] = std::max(least[writes[v].lba + i], v);
    };
    FILE *log = std::fopen(argv[3], "r");
    CHECK(log);
    char line[128];
    std::vector<uint64_t> acked;
    while (std::fgets(line, sizeof(line), log)) {
        unsigned long long v = 0, lba = 0;
        unsigned n = 0;
        const int got = std::sscanf(line + 1, "%llu %llu %u", &v, &lba, &n);
        if (line[0] == 's' && got == 3) {
            writes[v] = {lba, n, false};
            for (uint32_t i = 0; i < n; ++i)
                most[lba + i] = v;
        } else if (line[0] == 'a') {
            acked.push_back(v);
            if (!flushed_only) promise(v);
        } else if (line[0] == 'f') {
            snapshot[v] = acked;
        } else if (line[0] == 'F' && flushed_only) {
            for (uint64_t w : snapshot[v])
                promise(w);
        }
    }
    Sim sim(now_us());
    sim.wire.connect(std::atoi(argv[2]));
    sim.attach();
    std::vector<uint8_t> buf(kChunk);
    uint64_t checked = 0, newer = 0;
    for (const auto &[lba, high] : most) {
        CHECK(sim.once(kRead, lba, 512, buf.data()) == kOk);
        const uint64_t v = version_of(buf.data(), lba), low = least.count(lba) ? least[lba] : 0;
        if (v < low || v > high || (v && (lba < writes[v].lba || lba >= writes[v].lba + writes[v].n))) {
            std::printf("LOST sector %llu has version %llu, promised %llu, newest %llu\n",
                        (unsigned long long)lba, (unsigned long long)v, (unsigned long long)low,
                        (unsigned long long)high);
            return 1;
        }
        ++checked;
        newer += v > low;
    }
    std::printf("VERIFIED %llu sectors, %llu newer than promised\n", (unsigned long long)checked,
                (unsigned long long)newer);
    return 0;
}

int speed(int argc, char **argv) {
    CHECK(argc == 4);
    const bool write = !std::strcmp(argv[3], "write");
    Sim sim(now_us());
    sim.wire.connect(std::atoi(argv[2]));
    sim.attach();
    const uint32_t total = 8192; /* chunks: 256 MiB */
    uint32_t started = 0, done = 0;
    const uint64_t t0 = now_us();
    while (done < total) {
        for (Slot &s : sim.c.slot) {
            if (s.state == Slot::Done) {
                CHECK(s.status == kOk);
                s.state = Slot::Free;
                ++done;
            }
            if (s.state == Slot::Free && started < total) {
                s.state = Slot::Owned;
                sim.c.start(s, write ? kWrite : kRead, uint64_t(started) * 64u % (sim.c.disk.sectors - 64u),
                            kChunk, now_us());
                ++started;
            }
        }
        sim.step();
    }
    const double sec = double(now_us() - t0) / 1e6;
    uint8_t buf[4096] = {};
    const uint64_t t1 = now_us();
    for (uint32_t i = 0; i < 2000; ++i)
        CHECK(sim.once(write ? kWrite : kRead, i * 8u, 4096, buf) == kOk);
    std::printf("SPEED %s %.0f MB/s, 4 KiB one at a time %.0f us, resent=%u\n", argv[3],
                total * double(kChunk) / 1e6 / sec, double(now_us() - t1) / 2000.0, sim.c.resent);
    return 0;
}

/* What a hostile or broken frame may do: nothing. */
int frames() {
    CHECK(crc32(0, reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xCBF43926u);
    Sim sim(3);
    sim.wire.fd = -1;
    auto &c = sim.c;
    c.service(1);
    CHECK(!c.have_mac && sim.wire.out.size() == 1); /* only an ARP request so far */
    Frame arp(60);
    const uint8_t fixed[10] = {8, 6, 0, 1, 8, 0, 6, 4, 0, 1};
    std::memcpy(&arp[12], fixed, 10);
    std::memcpy(&arp[22], kServerMac, 6);
    std::memcpy(&arp[28], kServerIp, 4);
    std::memcpy(&arp[38], kSelfIp, 4);
    CHECK(c.mine(arp.data(), 60));
    c.receive(arp.data(), 60, 2); /* the PC asks for us: it gets an answer and we learn its address */
    CHECK(c.have_mac && sim.wire.out.size() == 2);
    arp[41] = 2;
    CHECK(!c.mine(arp.data(), 60)); /* somebody else's ARP goes to macOS */
    Frame ssh = sim.wire.from_pc(reinterpret_cast<const uint8_t *>("x"), 1);
    ssh[33] = 2;
    CHECK(!c.mine(ssh.data(), uint32_t(ssh.size())));

    c.up = c.attached = true;
    c.epoch = 5;
    Slot *s = c.take();
    c.start(*s, kRead, 0, 4096, 10);
    auto reply = [&](uint8_t status, uint16_t frag, uint32_t n, uint32_t id, uint32_t epoch,
                     uint8_t op = kRead) {
        std::vector<uint8_t> d(kHeader + n, 0x5A);
        Header h{};
        h.magic = kMagic;
        h.op = op | kReply;
        h.status = status;
        h.frag = frag;
        h.session = c.session;
        h.epoch = epoch;
        h.id = id;
        h.bytes = 4096;
        h.crc = crc32(crc32(0, reinterpret_cast<uint8_t *>(&h), kCrcAt), &d[kHeader], n);
        std::memcpy(d.data(), &h, kHeader);
        return sim.wire.from_pc(d.data(), d.size());
    };
    auto give = [&](Frame f) { return c.receive(f.data(), uint32_t(f.size()), 20); };
    CHECK(!give(reply(kOk, 3, 1428, s->id, 5)) && !s->have); /* past the end */
    CHECK(!give(reply(kOk, 0xFFFF, 1428, s->id, 5)) && !s->have);
    CHECK(!give(reply(kOk, 2, 1428, s->id, 5)) && !s->have);     /* wrong length for the last piece */
    CHECK(!give(reply(kOk, 0, 1428, s->id + 1, 5)) && !s->have); /* not our request */
    CHECK(!give(reply(kOk, 0, 1428, s->id, 4)) && !s->have);     /* an earlier server */
    Frame bad = reply(kOk, 0, 1428, s->id, 5);
    bad.back() ^= 1;
    CHECK(!give(bad) && !s->have && c.bad_frames == 1);
    Frame cut = reply(kOk, 0, 1428, s->id, 5);
    cut.resize(700);
    CHECK(!give(cut) && !s->have);
    for (uint32_t n = 0; n < 86; ++n) { /* short frames must not be read past their end */
        std::unique_ptr<uint8_t[]> exact(new uint8_t[n ? n : 1]);
        std::memcpy(exact.get(), bad.data(), n);
        if (c.mine(exact.get(), n)) c.receive(exact.get(), n, 20);
    }
    CHECK(!give(reply(kOk, 2, 1240, s->id, 5)) && !give(reply(kOk, 0, 1428, s->id, 5)));
    CHECK(!give(reply(kOk, 0, 1428, s->id, 5))); /* repeated */
    CHECK(give(reply(kOk, 1, 1428, s->id, 5)) == s && s->state == Slot::Done && s->status == kOk);
    c.give_up_us = 1000;
    s->state = Slot::Owned;
    c.start(*s, kRead, 0, 4096, 30);
    c.service(2000);
    CHECK(s->state == Slot::Done && s->status == kGone && c.gone);

    /* Server away: the first request waits the full time, the next ones only kGoneUs each. */
    c.give_up_us = 60000000;
    c.gone = false;
    uint64_t t = 1000000;
    auto wait_from = [&](Op op) {
        const uint64_t from = t;
        c.start(*s, op, 0, op == kRead ? 4096 : 0, t);
        while (s->state == Slot::Active)
            t = std::max(c.service(t), t + 1);
        CHECK(s->status == kGone);
        return t - from;
    };
    const uint64_t first = wait_from(kRead);
    CHECK(first >= 60000000 && first < 62000000 && !c.up);
    for (int i = 0; i < 20; ++i)
        CHECK(wait_from(i & 1 ? kFlush : kRead) < 2500000);
    c.start(*s, kRead, 0, 4096, t);
    Frame late = reply(kOk, 0, 1428, s->id, 5); /* any sign of life: full patience again */
    c.receive(late.data(), uint32_t(late.size()), t);
    CHECK(!c.gone);
    c.service(t + 5000000);
    CHECK(s->state == Slot::Active);

    /* What still needs a flush. */
    c.up = true;
    c.give_up_us = 0;
    s->state = Slot::Free;
    CHECK(!c.unsaved);
    Slot *w1 = c.take(), *f = c.take(), *w2 = c.take();
    auto done = [&](Slot *x, uint8_t status) {
        CHECK(give(reply(status, 0, 0, x->id, 5, x->op)) == x && x->status == status);
    };
    c.start(*w1, kWrite, 0, 512, 20);
    done(w1, kOk);
    CHECK(c.unsaved);
    c.start(*w2, kWrite, 8, 512, 20);
    c.start(*f, kFlush, 0, 0, 20);
    done(w2, kOk); /* finished after the flush started: not covered by it */
    done(f, kOk);
    CHECK(c.unsaved);
    c.start(*f, kFlush, 0, 0, 20);
    done(f, kIoError);
    CHECK(c.unsaved);
    c.start(*f, kFlush, 0, 0, 20);
    done(f, kOk);
    CHECK(!c.unsaved);
    c.start(*w1, kWrite, 0, 512, 20);
    done(w1, kIoError); /* may have changed the file */
    CHECK(c.unsaved);
    c.start(*f, kBye, 0, 0, 20);
    done(f, kOk);
    CHECK(!c.unsaved);

    /* A name without a terminator, at the first HELLO and again after a server restart. */
    c.attached = false;
    for (uint32_t epoch = 6; epoch < 8; ++epoch) {
        Hello body{9, 4096, kVersion, 0, {}};
        std::memset(body.name, 'x', sizeof(body.name));
        Header h{};
        h.magic = kMagic;
        h.op = kHello | kReply;
        h.session = c.session;
        h.epoch = epoch;
        h.id = c.hello_id;
        h.crc = crc32(crc32(0, reinterpret_cast<uint8_t *>(&h), kCrcAt), reinterpret_cast<uint8_t *>(&body),
                      sizeof(body));
        std::vector<uint8_t> d(kHeader + sizeof(body));
        std::memcpy(d.data(), &h, kHeader);
        std::memcpy(&d[kHeader], &body, sizeof(body));
        c.up = false;
        CHECK(!give(sim.wire.from_pc(d.data(), d.size())) && c.up && c.epoch == epoch);
        CHECK(c.disk.name[0] == 'x' && c.disk.name[sizeof(c.disk.name) - 1] == '\0');
    }
    std::puts("FRAMES OK");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "frames") return frames();
    if (mode == "run") return run(argc, argv);
    if (mode == "verify") return verify(argc, argv);
    if (mode == "speed") return speed(argc, argv);
    std::puts("frames run verify speed");
    return 2;
}
