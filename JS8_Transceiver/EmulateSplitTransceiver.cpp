/**
 * @file DXLabSuiteCommanderTransceiver.cpp
 * @brief Implementation of the DXLabSuiteCommanderTransceiver class
 * Helper decorator class that encapsulates  the emulation of split TX
 * operation.
 */

#include "EmulateSplitTransceiver.h"

#include <QLoggingCategory>

Q_DECLARE_LOGGING_CATEGORY(emulatesplittransceiver_js8)

namespace {
// [#277 / issue #6 2026-12-23] The Rx-dial restore after an emulated-split
// transmission is a single CAT write, and a rig still switching from Tx to
// Rx can drop it with no error (FT-891 via flrig, Dkane00; also reported on
// a 991A, W0IFM). The #277 guard in handle_update() substitutes the Rx
// frequency for the main window, which also hides the lost restore -- so
// when a later poll still finds the rig on the Tx dial, the restore is sent
// again. Bounded rather than timed: at most this many re-sends per Tx
// cycle, and only within this window after PTT off, so an operator who
// later tunes onto that dial on purpose is left alone. Chosen values: three
// re-sends spans several 1 s polls without running on; 15 s is comfortably
// past any Tx->Rx settle yet well short of a deliberate QSY.
int const max_restores{3};             // re-sends per transmission
qint64 const restore_window_ms{15000}; // after PTT off
} // namespace

EmulateSplitTransceiver::EmulateSplitTransceiver(
    std::unique_ptr<Transceiver> wrapped, QObject *parent)
    : Transceiver{parent}, wrapped_{std::move(wrapped)}, rx_frequency_{0},
      tx_frequency_{0}, split_{false} {
    // Connect update signal of wrapped Transceiver object instance to ours.
    connect(wrapped_.get(), &Transceiver::update, this,
            &EmulateSplitTransceiver::handle_update);

    // Connect other signals of wrapped Transceiver object to our
    // parent matching signals.
    connect(wrapped_.get(), &Transceiver::resolution, this,
            &Transceiver::resolution);
    connect(wrapped_.get(), &Transceiver::finished, this,
            &Transceiver::finished);
    connect(wrapped_.get(), &Transceiver::failure, this, &Transceiver::failure);
    connect(wrapped_.get(), &Transceiver::meters_unavailable, this,
            &Transceiver::meters_unavailable); // [TODO #316]
}

void EmulateSplitTransceiver::set(TransceiverState const &s,
                                  unsigned sequence_number) noexcept {
    qCDebug(emulatesplittransceiver_js8)
        << "EmulateSplitTransceiver::set: state:" << s
        << "#:" << sequence_number;

    // save for use in updates
    rx_frequency_ = s.frequency();
    tx_frequency_ = s.tx_frequency();
    split_ = s.split();

    // Track the key/unkey edge for the lost-restore re-send in
    // handle_update(). Reset the budget each time PTT is asserted; start
    // the window the moment PTT drops.
    if (s.ptt()) {
        since_unkey_.invalidate();
        restores_left_ = max_restores;
    } else if (last_set_.ptt()) {
        since_unkey_.start();
    }
    last_set_ = s;

    TransceiverState emulated_state{s};
    if (s.ptt() && split_)
        emulated_state.frequency(s.tx_frequency());
    emulated_state.split(false);
    emulated_state.tx_frequency(0);
    wrapped_->set(emulated_state, sequence_number);
}

void EmulateSplitTransceiver::handle_update(TransceiverState const &state,
                                            unsigned sequence_number) {
    qCDebug(emulatesplittransceiver_js8)
        << "EmulateSplitTransceiver::handle_update: from wrapped:" << state;

    if (state.split()) {
        Q_EMIT failure(
            tr("Emulated split mode requires rig to be in simplex mode"));
    } else {
        TransceiverState new_state{state};
        // Follow the rig if in RX mode.
        if (state.ptt())
            new_state.frequency(rx_frequency_);
        // [#277 2026-09-26, operator] AND FOR AS LONG AS THE RIG STILL
        // REPORTS THE TX DIAL AFTER PTT DROPS. Emulated split moves the
        // rig's one VFO for transmit and moves it back afterwards, and
        // that restore is a CAT write: the rig can report ptt=false
        // while physically still on the transmit frequency. The line
        // above stops substituting the moment ptt clears, so such a
        // reading would reach the main window as a genuine dial change.
        // Not fixed with a settling delay: the duration belongs to the
        // radio and no honest constant exists for it. Not fixed by
        // confirming across two polls: both reads agree, because the
        // transmit dial is genuinely where the rig is. Fixed by
        // RECOGNISING THE VALUE -- this class asked for that frequency
        // itself and still holds both sides of the swap, so the tail of
        // the artifact is identifiable with no new state and no timer.
        // Cost, accepted: an operator who tunes DELIBERATELY to exactly
        // the emulated transmit dial (a few hundred Hz off the operating
        // frequency, and only while emulated split is in use) is not
        // followed until the dial moves off that value again.
        //
        // [#277 2026-09-27, HONEST CORRECTION] THIS BRANCH HAS NEVER
        // BEEN OBSERVED TO FIRE. It is a guard for a slow CAT restore,
        // and it is kept as one. The 2026-09-26 field capture it was
        // written for had no ptt in the record, so it was ASSUMED to be
        // this window; the same symptom captured WITH ptt on 2026-09-27
        // showed ptt still TRUE, which is a different window entirely
        // and is closed in UI_Constructor::operatingDial(). The earlier
        // claim here that m_freqNominal absorbs the stale value is also
        // withdrawn: the 09-27 record shows the nominal staying correct,
        // because the unkeyed branch of the rig-state handler reads the
        // frequency this class has already substituted.
        //
        // [#277 / issue #6 2026-12-23, NOW OBSERVED] The branch does fire
        // in the field: a Yaesu FT-891 through flrig dropped the restore
        // whenever it arrived 150-163 ms after PTT off (Dkane00, with
        // flrig traces), and a 991A shows the same. The guard keeps the
        // UI honest, but on its own it also hides that the rig never
        // moved back and nothing re-sends the restore -- so the re-send
        // below was added.
        else if (split_ && tx_frequency_ && rx_frequency_ != tx_frequency_ &&
                 state.frequency() == tx_frequency_) {
            new_state.frequency(rx_frequency_);

            // [#277 / issue #6] The substitution above hides the Tx dial
            // from the main window, so a lost restore would go unseen --
            // the rig would keep receiving on the Tx dial with nothing to
            // move it back. Re-send the restore, within budget and window.
            // Queued, because the wrapped transceiver is still inside its
            // own update signal here.
            if (restores_left_ > 0 && !restore_queued_ &&
                since_unkey_.isValid() &&
                !since_unkey_.hasExpired(restore_window_ms)) {
                restore_queued_ = true;
                QMetaObject::invokeMethod(
                    this,
                    [this, sequence_number]() {
                        restore_rx_dial(sequence_number);
                    },
                    Qt::QueuedConnection);
            }
        }

        // These are always what was requested in prior set state operation
        new_state.tx_frequency(tx_frequency_);
        new_state.split(split_);

        qCDebug(emulatesplittransceiver_js8)
            << "EmulateSplitTransceiver::handle_update: signalling:" << state;

        // signal emulated state
        Q_EMIT update(new_state, sequence_number);
    }
}

void EmulateSplitTransceiver::restore_rx_dial(unsigned sequence_number) {
    restore_queued_ = false;
    // A new transmission, or going offline, may have arrived first.
    if (last_set_.ptt() || !last_set_.online())
        return;
    --restores_left_;
    qCWarning(emulatesplittransceiver_js8)
        << "rig still on the transmit dial" << tx_frequency_
        << "after PTT off, restoring" << rx_frequency_ << "again,"
        << restores_left_ << "tries left";
    // Re-issue the restore exactly as set() did for the unkey: the last
    // requested state (Rx frequency, mode, PTT off), with split emulation
    // flattened the same way.
    TransceiverState s{last_set_};
    s.split(false);
    s.tx_frequency(0);
    wrapped_->set(s, sequence_number);
}

Q_LOGGING_CATEGORY(emulatesplittransceiver_js8, "emulatesplittransceiver.js8",
                   QtWarningMsg)
