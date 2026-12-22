/* Host tests for the Bluetooth UART service, the HCI observers and the address lookup. The UART here is a model
 * with simulated time: register reads and writes cost time, bytes take 3.33 us, and RTS works as on a 16550A with
 * automatic flow control. */

#include "bt_address.hpp"
#include "bt_h4.hpp"
#include "bt_hci.hpp"
#include "bt_uart.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

using namespace malum::bt;

#define CHECK(x)                                                                                                  \
    do {                                                                                                          \
        if (!(x)) {                                                                                               \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            std::exit(1);                                                                                         \
        }                                                                                                         \
    } while (0)

struct Model {
    static constexpr double kByte = 10e9 / 3e6; /* ns */
    uint32_t depth = 32;
    double access = 150; /* ns for one register access */
    bool flow_control = true;

    double now = 0, tx_done = 0, rx_next = 0;
    std::deque<uint8_t> tx, rx;
    bool shifting = false, rts = true, loop = false;
    uint32_t ier = 0, lcr = 3, errors = 0;
    std::vector<uint8_t> wire;     /* what the chip received */
    std::deque<uint8_t> from_chip; /* what the chip wants to send */
    uint32_t lost_tx = 0;

    void arrive(uint8_t b) {
        if (rx.size() >= depth)
            errors |= uart::kLsrOverrun;
        else
            rx.push_back(b);
        if (rx.size() >= depth / 2) rts = false;
    }
    void run() {
        while (shifting || !tx.empty()) {
            if (!shifting) {
                shifting = true;
                tx_done = (tx_done > now - access ? tx_done : now - access) + kByte;
            }
            if (tx_done > now) break;
            if (loop)
                arrive(tx.front());
            else
                wire.push_back(tx.front());
            tx.pop_front();
            shifting = false;
        }
        while (!from_chip.empty() && (rts || !flow_control) && rx_next <= now) {
            arrive(from_chip.front());
            from_chip.pop_front();
            rx_next = (rx_next > now - kByte ? rx_next : now) + kByte;
        }
    }
    void spend(double ns) {
        const double end = now + ns;
        while (now < end) {
            now = now + 100 < end ? now + 100 : end;
            run();
        }
    }
    bool interrupt() const {
        return ((ier & uart::kIerRx) && !rx.empty()) || ((ier & uart::kIerTx) && tx.empty());
    }
    uint32_t read(uint32_t reg) {
        spend(access);
        if (reg == uart::kData) {
            if (rx.empty()) return 0;
            const uint8_t b = rx.front();
            rx.pop_front();
            if (rx.empty()) rts = true;
            return b;
        }
        if (reg == uart::kLsr) {
            const uint32_t v = (rx.empty() ? 0 : uart::kLsrData) | (tx.empty() ? uart::kLsrTxEmpty : 0) | errors;
            errors = 0;
            return v;
        }
        return 0;
    }
    void write(uint32_t reg, uint32_t v) {
        spend(access);
        const bool dlab = lcr & uart::kLcrDlab;
        if (reg == uart::kData && !dlab) {
            if (tx.size() >= depth)
                ++lost_tx;
            else
                tx.push_back(uint8_t(v));
        } else if (reg == uart::kIer && !dlab) {
            ier = v;
        } else if (reg == uart::kLcr) {
            lcr = v;
        } else if (reg == uart::kMcr) {
            loop = v & uart::kMcrLoop;
        } else if (reg == uart::kFcr) {
            tx.clear();
            rx.clear();
            shifting = false;
            rts = true;
        }
    }
};

struct Io {
    Model *m;
    uint32_t rd32(uint32_t r) const { return m->read(r); }
    void wr32(uint32_t r, uint32_t v) const { m->write(r, v); }
};

static std::unique_ptr<UartPort> make_port(uint32_t fifo) {
    auto p = std::make_unique<UartPort>();
    std::memset(static_cast<void *>(p.get()), 0, sizeof(UartPort));
    p->fifo = fifo;
    p->interrupts = p->receiving = p->transmitting = true;
    return p;
}

static void test_uart_transmit() {
    for (uint32_t depth : {16u, 32u, 64u}) {
        Model m;
        m.depth = depth;
        Io io{&m};
        auto p = make_port(depth);
        std::vector<uint8_t> want;
        const uint32_t total = 60000;
        while (m.wire.size() < total && m.now < 1e9) {
            while (want.size() < total && p->tx.space()) {
                want.push_back(uint8_t(want.size() * 13));
                p->tx.push(want.back());
            }
            if (!p->ier) p->update_ier(io);
            m.interrupt() ? (m.spend(5000), (void)p->interrupt(io)) : m.spend(500);
        }
        CHECK(!m.lost_tx);
        CHECK(m.wire == want);
        /* 5 us from interrupt to handler costs at most a quarter of the wire with the smallest FIFO. */
        CHECK(total / (m.now / 1e9) > (depth == 16 ? 210e3 : 250e3));
    }
}

static void test_uart_receive() {
    for (uint32_t depth : {16u, 32u, 64u}) {
        Model m;
        m.depth = depth;
        Io io{&m};
        auto p = make_port(depth);
        std::vector<uint8_t> want, got;
        for (uint32_t i = 0; i < 100000; ++i) {
            want.push_back(uint8_t(i * 7 + (i >> 8)));
            m.from_chip.push_back(want.back());
        }
        p->update_ier(io);
        bool paused = false;
        while (got.size() < want.size() && m.now < 3e9) {
            m.interrupt() ? (m.spend(5000), (void)p->interrupt(io)) : m.spend(500);
            /* The reader sleeps until the ring has filled once: RTS must hold the chip, nothing may be lost. */
            if (!paused && p->rx.space()) continue;
            if (!paused) {
                m.spend(5e6);
                CHECK(!(p->ier & uart::kIerRx));
                paused = true;
            }
            while (p->rx.count())
                got.push_back(p->rx.pop());
            (void)p->service(io);
        }
        /* fewer than a ring full may be left at the end */
        CHECK(got == want);
        CHECK(!p->counters.overruns && p->counters.rx_paused >= 1);
        CHECK(p->counters.rx_bytes == want.size());
    }
}

/* Packets of every kind, then a comparison with waking the worker at every interrupt that brought bytes. */
static void test_uart_wake_per_packet() {
    for (uint32_t depth : {16u, 32u, 64u}) {
        Model m;
        m.depth = depth;
        Io io{&m};
        auto p = make_port(depth);
        std::vector<uint8_t> want;
        auto packet = [&](std::vector<uint8_t> head, uint32_t size) {
            want.insert(want.end(), head.begin(), head.end());
            for (uint32_t i = 0; i < size; ++i)
                want.push_back(uint8_t(i)); /* holds every packet type, too */
        };
        uint32_t packets = 0;
        for (uint32_t i = 0; i < 40; ++i, packets += 6) {
            const uint32_t acl = 1 + i * 26;
            packet({2, 0x40, 0x20, uint8_t(acl), uint8_t(acl >> 8)}, acl);
            packet({3, 0x41, 0x00, 60}, 60);
            packet({4, 0x3e, uint8_t(i)}, i);
            packet({4, 0x01, 0}, 0);
            packet({5, 0x42, 0x00, uint8_t(acl), uint8_t(0x40 | acl >> 8)}, acl);
            packet({2, 0x40, 0x20, 0, 0}, 0);
        }
        m.from_chip.assign(want.begin(), want.end());
        std::vector<uint8_t> got;
        uint32_t wakes = 0, plain = 0;
        p->update_ier(io);
        while (m.now < 1e9 && (got.size() < want.size() || !m.from_chip.empty())) {
            if (!m.interrupt()) {
                m.spend(500);
                continue;
            }
            m.spend(3000);
            (void)p->interrupt(io);
            plain += p->rx.count() != 0;
            if (!p->wants_worker()) continue;
            ++wakes;
            while (p->rx.count())
                got.push_back(p->rx.pop());
            p->packet_ready = false;
        }
        CHECK(got == want); /* the last packet arrived without anything after it to push it through */
        CHECK(wakes <= packets + want.size() / UartPort::kLongPacket + 1 && wakes < plain / 3);
        p->rx.push(0x77);
        CHECK(!p->wants_worker() && p->edge.ends(0x77)); /* lost framing is noticed at once */
        p->clear_rx();
        CHECK(!p->rx.count() && !p->packet_ready && !p->edge.left && !p->edge.type);
    }
}

static void test_uart_errors() {
    Model m;
    m.depth = 16;
    m.flow_control = false;
    Io io{&m};
    auto p = make_port(16);
    for (uint32_t i = 0; i < 100; ++i)
        m.from_chip.push_back(uint8_t(i));
    m.spend(1e6);
    CHECK(p->service(io));
    CHECK(p->counters.overruns == 1);

    /* An interrupt line that is stuck without work is given up, not served forever. */
    Model idle;
    Io quiet{&idle};
    auto q = make_port(16);
    uint32_t n = 0;
    while (q->interrupts && n < 100000) {
        q->interrupt(quiet);
        ++n;
    }
    CHECK(n == UartPort::kIdleInterruptLimit && !idle.ier);
    /* Polling goes on. */
    idle.from_chip.push_back(9);
    idle.spend(1e4);
    CHECK(q->service(quiet) && q->rx.pop() == 9 && !idle.ier);
    q->stop(quiet);
    idle.from_chip.push_back(9);
    idle.spend(1e4);
    CHECK(!q->service(quiet));
}

static void test_uart_fifo_probe() {
    for (uint32_t depth : {16u, 32u, 64u, 128u}) {
        Model m;
        m.depth = depth;
        CHECK(probe_fifo(Io{&m}, [&](uint32_t us) { m.spend(us * 1e3); }) == (depth > 64 ? 64 : depth));
        CHECK(!m.loop && m.rx.empty() && m.wire.empty());
    }
    struct Dead {
        uint32_t rd32(uint32_t) const { return 0; }
        void wr32(uint32_t, uint32_t) const {}
    };
    CHECK(probe_fifo(Dead{}, [](uint32_t) {}) == uart::kFifoDefault);
}

static std::vector<uint8_t> complete(uint16_t opcode, uint8_t status, std::vector<uint8_t> rest = {}) {
    std::vector<uint8_t> p{4, 14, uint8_t(4 + rest.size()), 1, uint8_t(opcode), uint8_t(opcode >> 8), status};
    p.insert(p.end(), rest.begin(), rest.end());
    return p;
}

static void test_hci_journal() {
    LinkJournal j{};
    auto note = [&](std::vector<uint8_t> p) { j.note(p.data(), uint32_t(p.size())); };
    note(complete(0x2031, 0x01));
    note(complete(0x2031, 0x01));
    note(complete(0x0c03, 0));
    note({4, 15, 4, 0x0c, 1, 0x05, 0x04}); /* Command Status, Create Connection, disallowed */
    note({4, 15, 4, 0x00, 1, 0x05, 0x04});
    note({4, 16, 1, 0x42});
    note({4, 26, 1, 1});
    note({4, 5, 4, 0, 1, 0, 0x08});
    note({4, 5, 4, 0, 1, 0, 0x13}); /* the other side hung up: not a fault */
    note({4, 14, 4, 1});            /* cut short */
    CHECK(j.used == 2 && j.refused[0].opcode == 0x2031 && j.refused[0].status == 1 && j.refused[0].count == 2);
    CHECK(j.refused[1].opcode == 0x0405 && j.refused[1].status == 0x0c && j.refused[1].count == 1);
    CHECK(j.hardware_errors == 1 && j.last_hardware_error == 0x42 && j.overflows == 1 && j.link_timeouts == 1);
    for (uint32_t i = 0; i < 100; ++i)
        note(complete(uint16_t(0x2000 + i), 0x11));
    CHECK(j.used == LinkJournal::kSlots);
}

static void test_hci_offloads() {
    LinkJournal j{};
    H4Commands tx{};
    auto host = [&](std::vector<uint8_t> p) {
        for (auto b : p)
            if (tx.completes(b)) j.sent(tx.opcode, tx.first);
    };
    auto chip = [&](std::vector<uint8_t> p) { j.note(p.data(), uint32_t(p.size())); };
    host({1, 0xe9, 0xfc, 2, 0x02, 0x99});
    host({1, 0xe9, 0xfc, 2, 0x02, 0x77}); /* same function, other parameters */
    host({1, 0xe9, 0xfc, 1, 0x1e});
    host({1, 0x4e, 0xfd, 1, 0x02});
    host({1, 0xe9, 0xfc, 0}); /* nothing left over from the command before */
    CHECK(j.offloads_used == 4 && j.used == 0);
    CHECK(j.offloads[0].opcode == 0xfce9 && j.offloads[0].status == 2 && j.offloads[0].count == 2);
    CHECK(j.offloads[1].status == 0x1e && j.offloads[2].opcode == 0xfd4e && j.offloads[3].status == 0);
    host({1, 0x0c, 0x20, 2, 1, 0});
    chip(complete(0x2005, 0x0c));
    CHECK(j.address_stale && j.address_refused_busy == 1 && j.address_refused_idle == 0);
    host({1, 0x0c, 0x20, 2, 0, 1}); /* scan off: the second byte is not the switch */
    chip(complete(0x2005, 0));
    CHECK(!j.address_stale && j.address_set == 1 && j.used == 1);
    chip(complete(0x2005, 0x0c));
    CHECK(j.address_stale && j.address_refused_idle == 1);
    host({1, 0x0a, 0x20, 1, 1});
    chip(complete(0x2005, 0x0c));
    CHECK(j.address_refused_busy == 2);
    host({1, 0x03, 0x0c, 0}); /* a reset stops both */
    chip(complete(0x2005, 0x0c));
    CHECK(j.address_refused_idle == 2 && j.address_set == 1);
}

struct Voice {
    H4Commands tx{};
    H4Receive rx{};
    ChipReports reports{};
    ScoRoute sco{};
    std::vector<uint8_t> to_chip, to_host;

    Voice() {
        sco.keep = true;
        sco.route[0] = 1;
        sco.route[4] = 7;
        sco.open();
    }
    void host(std::vector<uint8_t> p) {
        for (auto b : p)
            if (tx.completes(b)) sco.host_command(tx.opcode);
    }
    void chip(std::vector<uint8_t> p) {
        auto write = [&](const uint8_t *b, unsigned n) { to_host.insert(to_host.end(), b, b + n); };
        for (auto byte : p)
            rx.receive(byte, reports, write, [&](const uint8_t *q, unsigned n) {
                if (q[1] != 14) return true;
                const auto next = sco.command_complete(q, n, [&](const uint8_t *c, uint32_t k) {
                    if (!tx.between()) return false;
                    to_chip.insert(to_chip.end(), c, c + k);
                    return true;
                });
                if (next == ScoRoute::Next::Swallow) write(sco.held, sco.held_size);
                return next == ScoRoute::Next::Deliver;
            });
    }
};

static void test_hci_voice_route() {
    const std::vector<uint8_t> reset{1, 3, 12, 0};
    const std::vector<uint8_t> write{1, 0x1c, 0xfc, 5, 1, 0, 0, 0, 7};
    {
        Voice v;
        v.host(reset);
        v.chip(complete(0x0c03, 0));
        CHECK(v.to_host.empty() && v.to_chip == write);
        v.chip({4, 0xff, 2, 9, 9}); /* other events still pass while the route is written */
        CHECK(v.to_host == std::vector<uint8_t>({4, 0xff, 2, 9, 9}));
        v.to_host.clear();
        v.chip(complete(0xfc1c, 0));
        CHECK(v.to_host == complete(0x0c03, 0) && v.sco.rewrites == 1 && !v.sco.failures);
    }
    { /* a failed reset, one nobody asked for, and a route set by macOS are all left alone */
        Voice v;
        v.host(reset);
        v.chip(complete(0x0c03, 3));
        v.chip(complete(0x0c03, 0));
        v.host({1, 0x1c, 0xfc, 5, 0, 0, 0, 0, 0});
        v.chip(complete(0xfc1c, 0));
        v.host(reset);
        v.chip(complete(0x0c03, 0));
        CHECK(v.to_chip.empty() && v.to_host.size() == 28);
    }
    { /* mid-packet: do not break the stream, deliver the event */
        Voice v;
        v.host(reset);
        v.host({1, 0x05});
        v.chip(complete(0x0c03, 0));
        CHECK(v.to_chip.empty() && v.to_host == complete(0x0c03, 0) && v.sco.failures == 1);
    }
    { /* the chip answers too late: the reset was delivered at the deadline, the answer goes nowhere */
        Voice v;
        v.host(reset);
        v.chip(complete(0x0c03, 0));
        v.sco.held_size = 0u; /* what the driver does at the deadline */
        v.chip(complete(0xfc1c, 0));
        CHECK(v.to_host.empty() && !v.sco.waiting);
    }
    { /* it never answers, and macOS writes the route itself: macOS gets its own answer */
        Voice v;
        v.host(reset);
        v.chip(complete(0x0c03, 0));
        v.sco.held_size = 0u;
        v.host(write);
        v.chip(complete(0xfc1c, 0));
        CHECK(v.to_host == complete(0xfc1c, 0));
    }
    { /* kept by the chip: nothing is added */
        Voice v;
        v.sco.keep = false;
        v.host(reset);
        v.chip(complete(0x0c03, 0));
        CHECK(v.to_chip.empty() && v.to_host == complete(0x0c03, 0));
    }
}

/* What the controller says about itself has to reach macOS unchanged, apart from the chip number (0xfc79). */
static void test_hci_truthful() {
    Voice v;
    std::vector<uint8_t> all;
    for (const auto &q : kCapabilityQueries) {
        std::vector<uint8_t> rest;
        for (unsigned i = 0; i < 64; ++i)
            rest.push_back(uint8_t(q.opcode + i));
        for (uint8_t status : {0, 1}) {
            const auto p = complete(q.opcode, status, rest);
            all.insert(all.end(), p.begin(), p.end());
        }
    }
    v.chip(all);
    CHECK(v.to_host == all && !v.reports.substituted && !v.reports.bad_type);
    v.chip({0x77});
    CHECK(v.reports.bad_type == 1);
}

static void test_loopback() {
    for (bool damage : {false, true}) {
        auto t = std::make_unique<LoopbackTest>();
        t->begin(1021, 8, 64);
        auto feed = [&](std::vector<uint8_t> p) {
            for (auto b : p)
                t->receive(b);
        };
        uint8_t out[LoopbackTest::kMaxPacket];
        CHECK(!t->next(out));
        feed({4, 3, 11, 0, 0x2a, 1, 0, 0, 0, 0, 0, 0, 1, 0});
        feed(complete(0x1802, 0));
        CHECK(t->ready());
        unsigned round = 0;
        while (!t->done() && ++round < 100) {
            std::vector<std::vector<uint8_t>> sent;
            while (uint32_t n = t->next(out))
                sent.emplace_back(out, out + n);
            CHECK(sent.size() == 8 && t->in_flight == 8);
            for (auto &p : sent) {
                if (damage && round == 3) p[100] ^= 1;
                feed({4, 0x13, 5, 1, 0x2a, 1, 1, 0});
                feed(p);
            }
        }
        CHECK(t->done() && t->returned == 64 && t->payload == 64 * 1021 && t->wrong == (damage ? 8 : 0));
    }
    auto t = std::make_unique<LoopbackTest>();
    t->begin(1021, 8, 64);
    for (auto b : complete(0x1802, 1))
        t->receive(b);
    CHECK(t->done() && !t->ready());
}

static void test_address() {
    std::vector<uint8_t> strings, tree;
    auto be = [](std::vector<uint8_t> &v, uint32_t x) {
        for (int s = 24; s >= 0; s -= 8)
            v.push_back(uint8_t(x >> s));
    };
    auto text = [&](const char *s) {
        tree.insert(tree.end(), s, s + std::strlen(s) + 1);
        while (tree.size() & 3)
            tree.push_back(0);
    };
    auto prop = [&](const char *name, std::vector<uint8_t> value) {
        be(tree, 3);
        be(tree, uint32_t(value.size()));
        be(tree, uint32_t(strings.size()));
        strings.insert(strings.end(), name, name + std::strlen(name) + 1);
        tree.insert(tree.end(), value.begin(), value.end());
        while (tree.size() & 3)
            tree.push_back(0);
    };
    auto build = [&](std::vector<uint8_t> address) {
        strings.clear();
        tree.clear();
        const std::string path = "/soc/serial/bluetooth";
        be(tree, 1), text("");
        be(tree, 1), text("aliases");
        prop("bluetooth", std::vector<uint8_t>(path.c_str(), path.c_str() + path.size() + 1));
        be(tree, 2);
        be(tree, 1), text("soc");
        be(tree, 1), text("serial");
        be(tree, 1), text("bluetooth");
        prop("local-bd-address", address);
        for (int i = 0; i < 4; ++i)
            be(tree, 2);
        be(tree, 9);
        std::vector<uint8_t> out;
        const uint32_t n = uint32_t(tree.size()), k = uint32_t(strings.size());
        for (uint32_t x : {0xd00dfeedu, 40 + n + k, 40u, 40 + n, 40u, 17u, 16u, 0u, k, n})
            be(out, x);
        out.insert(out.end(), tree.begin(), tree.end());
        out.insert(out.end(), strings.begin(), strings.end());
        return out;
    };
    uint8_t got[6] = {};
    auto f = build({1, 2, 3, 4, 5, 6});
    CHECK(address_from_fdt(f.data(), uint32_t(f.size()), got) && !std::memcmp(got, "\1\2\3\4\5\6", 6));
    for (auto bad : {std::vector<uint8_t>(6, 0), std::vector<uint8_t>(6, 0xff), std::vector<uint8_t>(4, 1)}) {
        f = build(bad);
        CHECK(!address_from_fdt(f.data(), uint32_t(f.size()), got));
    }
    CHECK(!address_from_fdt(nullptr, 0, got));
}

int main(int argc, char **argv) {
    const struct {
        const char *name;
        void (*run)();
    } cases[] = {
        {"uart_transmit", test_uart_transmit},
        {"uart_receive", test_uart_receive},
        {"uart_errors", test_uart_errors},
        {"uart_fifo_probe", test_uart_fifo_probe},
        {"uart_wake_per_packet", test_uart_wake_per_packet},
        {"hci_journal", test_hci_journal},
        {"hci_offloads", test_hci_offloads},
        {"hci_voice_route", test_hci_voice_route},
        {"hci_truthful", test_hci_truthful},
        {"loopback", test_loopback},
        {"address", test_address},
    };
    for (const auto &c : cases) {
        if (argc == 2 && !std::strcmp(argv[1], c.name)) {
            c.run();
            return 0;
        }
    }
    std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}
