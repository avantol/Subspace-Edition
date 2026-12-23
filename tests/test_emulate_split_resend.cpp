// [#277 / issue #6] Deterministic check of the lost-restore re-send in
// EmulateSplitTransceiver, independent of any real radio.
//
// A fake wrapped rig records every set() it is given and emits update()
// only when the test tells it to, so it can model a rig that SILENTLY
// IGNORES the dial restore after PTT off (the FT-891 / 991A fault): it
// keeps reporting the transmit dial until the test decides it moved.
//
// Build (from the repo root):
//   MOC=$(command -v moc-qt6 || echo /usr/lib/qt6/libexec/moc)
//   "$MOC" JS8_Transceiver/Transceiver.h -o /tmp/moc_Transceiver.cpp
//   g++ -std=c++20 -fPIC -I. -I/tmp $(pkg-config --cflags Qt6Core) \
//       tests/test_emulate_split_resend.cpp \
//       JS8_Transceiver/EmulateSplitTransceiver.cpp \
//       JS8_Transceiver/Transceiver.cpp \
//       JS8_Main/Radio.cpp \
//       $(pkg-config --libs Qt6Core) -o build/test_emulate_split_resend
//   ./build/test_emulate_split_resend
//
// (Transceiver.cpp does #include "moc_Transceiver.cpp"; -I/tmp lets that
// include find the generated file.)

#include "JS8_Transceiver/EmulateSplitTransceiver.h"

#include <QCoreApplication>

#include <cstdio>
#include <vector>

using State = Transceiver::TransceiverState;

namespace {
Transceiver::Frequency const RX = 7110000;
Transceiver::Frequency const TX = 7110500; // Fake-It moved the dial up 500

int failures = 0;

void check(bool ok, char const *what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++failures;
}

// A wrapped rig under the test's control.
class FakeRig final : public Transceiver {
  public:
    explicit FakeRig(QObject *parent = nullptr) : Transceiver{parent} {}

    // Transceiver interface
    void set(State const &s, unsigned) noexcept override { sets_.push_back(s); }
    void start(unsigned) noexcept override {}
    void stop() noexcept override {}

    // Drive an asynchronous poll result up to the decorator.
    void poll(Transceiver::Frequency f, bool ptt) {
        State s;
        s.online(true);
        s.frequency(f);
        s.split(false); // a simplex rig never reports split in this path
        s.ptt(ptt);
        Q_EMIT update(s, 0);
    }

    std::vector<State> sets_;
};

// Build the client-side state JS8 would ask for.
State clientState(bool ptt) {
    State s;
    s.online(true);
    s.frequency(RX);
    s.tx_frequency(TX);
    s.split(true);
    s.ptt(ptt);
    return s;
}

// Run the queued (Qt::QueuedConnection) re-send, counting how many set()
// calls reach the wrapped rig while the event loop drains.
int drainResends(FakeRig &rig) {
    std::size_t const before = rig.sets_.size();
    QCoreApplication::processEvents();
    return int(rig.sets_.size() - before);
}

bool lastSetRestoredRx(FakeRig const &rig) {
    return !rig.sets_.empty() && rig.sets_.back().frequency() == RX &&
           !rig.sets_.back().ptt() && !rig.sets_.back().split() &&
           rig.sets_.back().tx_frequency() == 0;
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app{argc, argv};

    // ---- 1. Recovers from a missed return ---------------------------------
    {
        std::printf("1. recovers from a missed restore\n");
        auto raw = new FakeRig;
        FakeRig &rig = *raw;
        EmulateSplitTransceiver emu{std::unique_ptr<Transceiver>(raw)};

        emu.set(clientState(true), 0);  // key: rig moved to TX dial
        emu.set(clientState(false), 0); // unkey: restore sent (and ignored)
        check(drainResends(rig) == 0, "no re-send from set() alone");

        rig.poll(TX, false); // rig still on the transmit dial
        int n = drainResends(rig);
        check(n == 1, "one re-send queued when a poll still shows TX");
        check(lastSetRestoredRx(rig), "re-send carried the RX dial, PTT off");

        rig.poll(RX, false); // rig has now moved back
        check(drainResends(rig) == 0, "no further re-send once rig returns");
    }

    // ---- 2. No re-send on a normal, prompt return (no false positive) -----
    {
        std::printf("2. silent on a normal return\n");
        auto raw = new FakeRig;
        FakeRig &rig = *raw;
        EmulateSplitTransceiver emu{std::unique_ptr<Transceiver>(raw)};

        emu.set(clientState(true), 0);
        emu.set(clientState(false), 0);
        rig.poll(RX, false); // returned immediately
        check(drainResends(rig) == 0, "prompt return triggers nothing");
    }

    // ---- 3. Quiet once a new transmission has started ---------------------
    {
        std::printf("3. quiet during a new transmission\n");
        auto raw = new FakeRig;
        FakeRig &rig = *raw;
        EmulateSplitTransceiver emu{std::unique_ptr<Transceiver>(raw)};

        emu.set(clientState(true), 0);
        emu.set(clientState(false), 0);
        rig.poll(TX, false);         // stuck: queues a re-send
        emu.set(clientState(true), 0); // new TX keyed before it runs
        int n = drainResends(rig);
        // the queued restore must abort (PTT is back on); the only set()
        // during drain, if any, is never an RX restore while keyed
        check(n == 0, "queued re-send aborts when PTT is on again");
    }

    // ---- 4. Gives up after the budget, then leaves the dial alone ---------
    {
        std::printf("4. bounded to 3 re-sends, then leaves it alone\n");
        auto raw = new FakeRig;
        FakeRig &rig = *raw;
        EmulateSplitTransceiver emu{std::unique_ptr<Transceiver>(raw)};

        emu.set(clientState(true), 0);
        emu.set(clientState(false), 0);

        int total = 0;
        for (int i = 0; i < 6; ++i) { // rig never moves back
            rig.poll(TX, false);
            total += drainResends(rig);
        }
        check(total == 3, "exactly three re-sends, then it stops fighting");
    }

    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures,
                failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
