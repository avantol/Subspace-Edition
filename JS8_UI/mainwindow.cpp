/**
 * @file mainwindow.cpp
 * @brief source file that implements the JS8Call user interface
 *   executes member functions of the UI_Constructor class that provide
 *   all functionality of the JS8call main window
 */

#include "mainwindow.h"
#include "JS8_Main/StoragePaths.h"   // [#288] per-instance paths
#include "JS8_Widgets/ScreenRescue.h" // [#246]
#include "JS8_UI/SpeechBalloon.h" // [#255] close live hints at shutdown

#include <cstdlib>   // std::_Exit — shutdown watchdog (see ~UI_Constructor)
#include <random>    // noisefill: watermark-seeded Gaussian fill
#include <optional>  // [jttyprogress] a message's provisional line

#include "JS8_Widgets/BandActivityMessageDelegate.h"
#include "JS8_Main/FileTransfer.h"
#include "JS8_UI/ICS213Dialog.h"
#include "JS8_Main/ArqMonitor.h"
#include "JS8_UI/ArqMonitorWindow.h"
#include "JS8_UI/StationMonitorWindow.h" // [stamon]
#include "JS8_UI/WsjtxImport.h"          // [operator 2026-10-16]
#include "JS8_Main/NativeBinary.h"
#include "JS8_Include/SettingsGroup.h"

#include <QThread>
#include <QCheckBox>   // [autoreplynudge] "Don't ask again" in the prompt
#include <QPushButton> // [yesorder] tooltips on the prompt's own buttons
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QInputDialog>
#include <QPlainTextEdit>
#include <QUrl>
#include <QStandardPaths>
#include <QToolButton>
#include <QVBoxLayout>
#include <QScopeGuard> // [jttyprogress] the provisional line's clean-up

#ifdef JS8_ENABLE_FT2
#include "JS8_Mode/DecodeFT2.h"
#include "JS8_Mode/SubspacePreamble.h"
#include "JS8_Mode/ft2_bridge.h"
#include <array>
#include <cstring>
#include <vector>
#endif

#include "moc_mainwindow.cpp"

// TODO: Move to member:
static char message[29];
static char msgsent[29];
static int msgibits;

// How many milliseconds to wait before releasing PTT at end of transmission.
constexpr int TX_SWITCHOFF_DELAY = 200;

#ifdef JS8_ENABLE_FT2
int volatile itone[FT2_NUM_SYMBOLS]; // Max of JS8 (79) and FT2 (103)
float ft2_txwave[FT2_NWAVE];         // Pre-computed FT2 GFSK waveform
int ft2_txwave_len = 0;              // Actual waveform length
#else
int volatile itone[JS8_NUM_SYMBOLS]; // Audio tones for all Tx symbols
#endif
struct dec_data dec_data;            // for sharing with Fortran
struct specData specData;            // Used by plotter
std::mutex fftw_mutex;

namespace {
int ms_minute_error() {
    auto const now = DriftingDateTime::currentDateTimeLocal();
    auto const time = now.time();
    auto const second = time.second();

    return now.msecsTo(now.addSecs(second > 30 ? 60 - second : -second)) -
           time.msec();
}

namespace State {
constexpr QStringView Ready = u"Ready";
constexpr QStringView Send = u"Send";
constexpr QStringView Sending = u"Sending";
constexpr QStringView Tuning = u"Tuning";

QString timed(QStringView const state, int const delay) {
    auto time = std::div(delay, 60);

    if (time.quot && time.rem)
        return QString("%1 (%2m %3s)").arg(state).arg(time.quot).arg(time.rem);
    else if (time.quot)
        return QString("%1 (%2m)").arg(state).arg(time.quot);
    else
        return QString("%1 (%2s)").arg(state).arg(time.rem);
}
} // namespace State

#if 0
  int round(int numToRound, int multiple)
  {
   if(multiple == 0)
   {
    return numToRound;
   }

   int roundDown = ( (int) (numToRound) / multiple) * multiple;

   if(numToRound - roundDown > multiple/2){
    return roundDown + multiple;
   }

   return roundDown;
  }
#endif

int roundUp(int numToRound, int multiple) {
    if (multiple == 0) {
        return numToRound;
    }

    int roundDown = (numToRound / multiple) * multiple;
    return roundDown + multiple;
}

// Copy at most size bytes into the array, filling any unused size
// with spaces if less than size bytes were available to copy. For
// convenience, return a one past the end iterator, i.e., equal to
// array + size.

auto copyByteData(QByteArrayView const bytes, char *const array,
                  qsizetype const size) {
    return std::fill_n(
        std::copy_n(bytes.begin(), std::min(size, bytes.size()), array),
        size - bytes.size(), ' ');
}

// Copy at most size bytes into the array, padding out the message
// with spaces if less than size bytes were available to copy, and
// null-terminate it. Caller is responsible for ensuring that at
// least (size + 1) bytes of space are available.

void copyMessage(QStringView const string, char *const array,
                 qsizetype const size = 28) {
    *copyByteData(string.toLocal8Bit(), array, size) = '\0';
}

} // namespace

void UI_Constructor(); // explicit member function of the UI_Constructor class

void UI_Constructor::ensureMessageDock()
{
    if (messageDock_) return;

    messagePanel_ = new MessagePanel(inboxPath(), this);

    messageDock_ = new QDockWidget(tr("Message Inbox"), this);
    messageDock_->setObjectName("messageInboxDock"); // important for save/restoreState
    messageDock_->setWidget(messagePanel_);

    // Choose where it can dock:
    messageDock_->setAllowedAreas(Qt::LeftDockWidgetArea |
                                  Qt::RightDockWidgetArea |
                                  Qt::BottomDockWidgetArea);

    // Choose behavior:
    messageDock_->setFeatures(QDockWidget::DockWidgetMovable |
                              QDockWidget::DockWidgetFloatable |
                              QDockWidget::DockWidgetClosable);

    // Initial placement:
    addDockWidget(Qt::RightDockWidgetArea, messageDock_);

    // Optional: closing hides (default); ensure no auto-delete:
    messageDock_->setAttribute(Qt::WA_DeleteOnClose, false);

    // Make the menu action reflect visibility automatically:
    ui->actionShow_Message_Inbox->setCheckable(true);
    ui->actionShow_Message_Inbox->setChecked(messageDock_->isVisible());
    connect(messageDock_, &QDockWidget::visibilityChanged, this,
            [this](bool visible) {
                QSignalBlocker b(ui->actionShow_Message_Inbox);
                ui->actionShow_Message_Inbox->setChecked(visible);
            });

    // Handle reply function
    connect(messagePanel_, &MessagePanel::replyMessage, this,
                [this](const QString &text) {
                    addMessageText(text, true, true);
                    refreshInboxCounts();
                    displayCallActivity();
                });

    connect(messagePanel_, &MessagePanel::countsUpdated, this, [this]() {
            refreshInboxCounts();
            displayCallActivity();
            m_remoteInboxDirty = true; // [phone remote] the phone's Inbox
            remotePushChanged();
        });
}

void UI_Constructor::checkStartupWarnings() {
    checkVersion(false);  // Always check for updates at startup
    // [operator 2026-10-16] The WSJT-X import is offered FIRST, before
    // the callsign check opens Settings: an import that is accepted
    // brings the radio (and the call sign and grid if ours are empty)
    // and switches configuration, which restarts this window.
    if (offerWsjtxImport())
        return;
    ensureCallsignSet(false);
}

// [operator 2026-10-16] First start, once per station: a WSJT-X
// configuration with a radio is on this computer and none of ours has a
// radio set. Once one of ours has a radio the offer is retired unseen.
// Returns true when an import created a configuration (it is being
// switched to).
bool UI_Constructor::offerWsjtxImport() {
    if (m_settings->value("SsWsjtxImportOffered", false).toBool())
        return false;
    // [operator 2026-10-25] not on a MAGNET station: its File menu item is
    // hidden there too (applyMagnetJttyVisibility). Not marked offered, so
    // nothing is decided for the station should it stop being MAGNET.
    if (m_superSpotterSeen)
        return false;
    auto const hasRig = [](QString const &rig) {
        return !rig.isEmpty() && rig != QStringLiteral("None");
    };
    bool oursHasRig = hasRig(m_config.rig_name());
    if (!oursHasRig) {
        m_settings->beginGroup(QStringLiteral("MultiSettings"));
        for (auto const &name : m_settings->childGroups())
            if (hasRig(m_settings->value(name + QStringLiteral("/Configuration/Rig"))
                           .toString()))
                oursHasRig = true;
        m_settings->endGroup();
    }
    if (oursHasRig) {
        m_settings->setValue("SsWsjtxImportOffered", true);
        return false;
    }
    bool theirsHasRig = false;
    for (auto const &s : WsjtxImport::findConfigurations())
        if (s.hasRig) theirsHasRig = true;
    if (!theirsHasRig)
        return false; // asked again at a later start, should WSJT-X appear
    m_settings->setValue("SsWsjtxImportOffered", true);
    if (JS8MessageBox::query_message(
            this, tr("Import radio setup from WSJT-X"),
            tr("WSJT-X is set up on this computer.\n\n"
               "Do you want to copy a radio setup into a new "
               "configuration here?\n\n"
               "(Also available any time at File > Import radio setup "
               "from WSJT-X.)")) != JS8MessageBox::Yes)
        return false;
    return importFromWsjtx();
}

void initializeDummyData(); // JS8_Mainwindow/initializeDummyData.cpp

void initializeGroupMessage(); // JS8_Mainwindow/initializeGroupMessage.cpp

void UI_Constructor::initialize_fonts() {
    set_application_font(m_config.text_font());

    setTextEditFont(ui->textEditRX, m_config.rx_text_font());
    setTextEditFont(ui->extFreeTextMsgEdit, m_config.tx_text_font());

    displayActivity(true);
}

void UI_Constructor::on_the_minute() {
    if (minuteTimer.isSingleShot()) {
        minuteTimer.setSingleShot(false);
        minuteTimer.start(60 * 1000); // run free
    } else {
        auto const &ms_error = ms_minute_error();
        if (qAbs(ms_error) > 1000) // keep drift within +-1s
        {
            minuteTimer.setSingleShot(true);
            minuteTimer.start(ms_error + 60 * 1000);
        }
    }

    if (m_config.watchdog()) {
        incrementIdleTimer();
    } else {
        tx_watchdog(false);
    }
}

void UI_Constructor::tryBandHop() {
    // see if we need to hop bands...
    if (!m_config.auto_switch_bands()) {
        return;
    }

    // make sure we're not transmitting (split/fake-split shifts VFO during TX)
    if (isMessageQueuedForTransmit() || m_transmitting) {
        return;
    }

    // get the current band
    auto dialFreq = dialFrequency();
    if (dialFreq == 0) return;  // rig not yet connected

    auto currentBand = m_config.bands()->find(dialFreq);

    // get the stations list
    auto stations = m_config.stations()->station_list();

    // order stations by (switch_at, switch_until) time tuple
    std::stable_sort(
        stations.begin(), stations.end(),
        [](StationList::Station const &a, StationList::Station const &b) {
            return (a.switch_at_ < b.switch_at_) ||
                   (a.switch_at_ == b.switch_at_ &&
                    a.switch_until_ < b.switch_until_);
        });

    // we just set the date to a known y/m/d to make the comparisons easier
    QDateTime d = DriftingDateTime::currentDateTimeUtc();
    d.setDate(QDate(2000, 1, 1));

    QDateTime startOfDay =
        QDateTime(QDate(2000, 1, 1), QTime(0, 0), QTimeZone::utc());
    QDateTime endOfDay =
        QDateTime(QDate(2000, 1, 1), QTime(23, 59, 59, 999), QTimeZone::utc());

    StationList::Station *hopStation = nullptr;

    // See if we can find a needed band switch...
    // In the case of overlapping windows, choose the latest one
    foreach (auto station, stations) {
        // we can switch to this frequency if we're in the time range, inclusive
        // of switch_at, exclusive of switch_until and if we are switching to a
        // different frequency than the last hop. this allows us to switch bands
        // at that time, but then later we can later switch to a different band
        // if needed without the automatic band switching to take over
        bool inTimeRange =
            ((station.switch_at_ <= d &&
              d <= station.switch_until_) || // <- normal range, 12-16 && 6-8,
                                             // evaluated as 12 <= d <= 16 || 6
                                             // <= d <= 8

             (station.switch_until_ < station.switch_at_ &&
              ( // <- say for a range of 12->2 & 2->12;  12->2,
                  (station.switch_at_ <= d &&
                   d <= endOfDay) || //    should be evaluated as 12 <= d <=
                                     //    23:59 || 00:00 <= d <= 2
                  (startOfDay <= d && d <= station.switch_until_))));

        if (inTimeRange) {
            delete hopStation;
            hopStation = new StationList::Station(station);
        }
    }

    // If we have a candidate station, see if the hop is valid, and if so, do it
    if (hopStation != nullptr) {
        bool noOverride =
            (m_bandHopped ||
             (!m_bandHopped && hopStation->frequency_ != m_bandHoppedFreq));

        // Tolerance: ignore differences under 1 kHz (split TX offset, drift)
        bool freqIsDifferent = (std::abs((qint64)hopStation->frequency_ - (qint64)dialFreq) > 1000);

        bool canSwitch = (noOverride && freqIsDifferent);

        if (canSwitch) {
            qWarning() << "[BAND-HOP] canSwitch: hop=" << hopStation->frequency_
                       << "dial=" << dialFreq << "bandHopped=" << m_bandHopped
                       << "bandHoppedFreq=" << m_bandHoppedFreq;
            Frequency frequency = hopStation->frequency_;

            m_bandHopped = false;
            m_bandHoppedFreq = frequency;

            SelfDestructMessageBox *m = new SelfDestructMessageBox(
                30, "Scheduled Frequency Change",
                QString("A scheduled frequency change has arrived. The rig "
                        "frequency will be changed to %1 MHz in %2 second(s).")
                    .arg(Radio::frequency_MHz_string(frequency)),
                QMessageBox::Information, QMessageBox::Ok | QMessageBox::Cancel,
                QMessageBox::Ok, true, this);

            connect(m, &SelfDestructMessageBox::finished, this,
                    [this, m, frequency]() {
                        if (m->result() == QMessageBox::Ok) {
                            m_bandHopped = true;
                            setRig(frequency);
                        }
                        m->deleteLater();
                    });

            m->show();

#if 0
		  // TODO: jsherer - this is totally a hack because of the signal that gets emitted to clearActivity on band change...
          QTimer *t = new QTimer(this);
          t->setInterval(250);
          t->setSingleShot(true);
          connect(t, &QTimer::timeout, this, [this, frequency, dialFreq](){
              auto message = QString("Scheduled frequency switch from %1 MHz to %2 MHz");
              message = message.arg(Radio::frequency_MHz_string(dialFreq));
              message = message.arg(Radio::frequency_MHz_string(frequency));
              writeNoticeTextToUI(DriftingDateTime::currentDateTimeUtc(), message);
          });
          t->start();
#endif

            return;
        }

        delete hopStation;
    }
}

void UI_Constructor::manualBandHop(const StationList::Station station) {
    // make sure we're not transmitting
    if (isMessageQueuedForTransmit()) {
        return;
    }

    Frequency frequency = station.frequency_;

    m_bandHopped = true;
    m_bandHoppedFreq = frequency;
    setRig(frequency);
}

//--------------------------------------------------- UI_Constructor destructor
UI_Constructor::~UI_Constructor() {
    // [reachport2] audit item 14: the python's atexit restored the
    // operator's speed on EVERY exit; app quit mid-attempt must too.
    if (m_reach.active)
        reachStop(QStringLiteral("app shutting down"));
    // [#187 intelminer] Join the mining thread before teardown: the
    // interruption lands within milliseconds (checked per line), an
    // aborted mine never renames its temp file, and the next launch
    // re-mines. Without this the process tore down under a running
    // writer -- noise, never corruption (temp + atomic rename), but
    // not clean.
    if (m_intelMineThread) {
        m_intelMineThread->requestInterruption();
        m_intelMineThread->wait();
    }
#ifdef JS8_ENABLE_FT2
    m_l2DecodeTimer.stop();
    m_l2DecodeWatcher.waitForFinished();
#ifdef JS8_ENABLE_JTTY
    m_jttyTimer.stop();
    m_jttyWatcher.waitForFinished();
#endif
#endif

    {
        std::lock_guard<std::mutex> lock(fftw_mutex);
        fftwf_export_wisdom_to_filename(wisdomFileName());
    }

    // [SHUTDOWN WATCHDOG 2026-07-23] These joins used to be unbounded,
    // and the audio one could block FOREVER. Captured deadlock
    // (~/bench-audio/hang-20260723T041629Z.txt, gdb):
    //
    //   main   ~UI_Constructor -> QThread::wait()          [blocked]
    //   audio  SoundInput::stop() -> ma_device_uninit()
    //          -> pthread_join(worker)                     [blocked]
    //   worker ma_device_data_loop__pulse -> pa_mainloop_poll -> ppoll
    //                                                      [never returns]
    //
    // A device re-enumeration (USB codec re-added; its server index had
    // jumped) destroys our server-side streams — pactl showed ZERO
    // source-outputs and ZERO sink-inputs — but miniaudio's PulseAudio
    // worker never notices and keeps polling dead descriptors. The
    // uninit join then waits on a thread that will never exit, so the
    // window vanishes while the PROCESS lives on holding JS8Call.lock,
    // blocking every relaunch until it is killed by hand.
    //
    // Joining these threads at shutdown buys nothing — the process is
    // dying and the OS reclaims everything; the join exists only to
    // prevent use-after-free in a RUNNING process. So bound EVERY join
    // and, if any overruns, force-exit. Settings are synced first
    // because the force-exit path skips destructors and atexit handlers.
    //
    // [2026-07-23 hardening] EVERY thread wait is now bounded, not just
    // the audio ones. The earlier version left m_networkThread.wait()
    // unbounded AND ordered it FIRST — so a wedged network thread would
    // hang before the audio watchdog ever ran (and the update-check now
    // owns a QNetworkAccessManager). Quit all, then wait each with a
    // deadline; ANY overrun => _Exit.
    constexpr int SHUTDOWN_JOIN_MS = 3000;
    m_networkThread.quit();
    m_audioThread.quit();
    m_notificationAudioThread.quit();

    bool const netJoined    = m_networkThread.wait(SHUTDOWN_JOIN_MS);
    bool const audioJoined  = m_audioThread.wait(SHUTDOWN_JOIN_MS);
    bool const notifyJoined = m_notificationAudioThread.wait(SHUTDOWN_JOIN_MS);

    m_decoder.quit();

    remove_child_from_event_filter(this);

    if (!netJoined || !audioJoined || !notifyJoined) {
        // Name the actual stuck thread(s) — don't assume audio. The
        // audio case (audio=false) is miniaudio's PulseAudio worker
        // wedged in pa_mainloop_poll after a device/route change; a
        // stuck net/notify thread has a different cause.
        QStringList stuck;
        if (!netJoined) stuck << QStringLiteral("network");
        if (!audioJoined) stuck << QStringLiteral("audio(miniaudio/pulse)");
        if (!notifyJoined) stuck << QStringLiteral("notify-audio");
        qWarning() << "[SHUTDOWN] worker thread(s) did not exit within"
                   << SHUTDOWN_JOIN_MS << "ms — stuck:" << stuck.join(", ")
                   << "(net=" << netJoined << "audio=" << audioJoined
                   << "notify=" << notifyJoined
                   << "). Forcing exit.";
        if (m_settings) {
            m_settings->sync();
        }
        // [2026-07-24 lockclean] _Exit bypasses the QLockFile destructor,
        // so main()'s JS8Call.lock is NOT removed — and it is created
        // with setStaleLockTime(0), so the NEXT launch never treats the
        // orphaned lock as stale: it blocks on "Another instance may be
        // running" BEFORE diag logging starts, which looks exactly like
        // the app "didn't come back" after a config-switch/exit that hit
        // this force-exit (operator-observed 2026-07-24, Default→IC-7300
        // switch). Remove the lock ourselves so the force-exit is
        // actually recoverable — the whole point of forcing it. Path
        // mirrors main.cpp: TempLocation + pathApplicationName() +
        // ".lock". [#288] The literal "JS8Call.lock" that stood here
        // was the DEFAULT instance's lock: a --rig-name instance
        // force-exiting removed the OTHER instance's lock and left its
        // own orphaned, so its next launch blocked on "Another
        // instance may be running".
        QString const lockPath =
            QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            QLatin1Char('/') + StoragePaths::pathApplicationName() +
            QStringLiteral(".lock");
        if (QFile::remove(lockPath)) {
            qWarning() << "[SHUTDOWN] removed stale lock" << lockPath
                       << "so relaunch comes up clean";
        }
        std::_Exit(0);
    }
}

//-------------------------------------------------------- writeSettings()
void UI_Constructor::writeSettings() {
    // Spots Map persists in its own settings group; must run while the
    // window's visibility state is still meaningful (pre-close).
    if (m_spotMapWindow) {
        m_spotMapWindow->beginShutdown(); // [visrace2] before the save
        m_spotMapWindow->saveSettings();
    }
    if (m_arqMonitorWindow) // [#153] same pre-close persistence rule
        m_arqMonitorWindow->saveSettings();

    m_settings->beginGroup("UI_Constructor");
    m_settings->setValue("geometry", saveGeometry());
    m_settings->setValue("geometryNoControls", m_geometryNoControls);
    m_settings->setValue("state", saveState());

    m_settings->setValue("MainSplitter", ui->mainSplitter->saveState());
    m_settings->setValue("TextHorizontalSplitter",
                         ui->textHorizontalSplitter->saveState());
    m_settings->setValue("BandActivityVisible",
                         ui->tableWidgetRXAll->isVisible());
    m_settings->setValue("BandHBActivityVisible",
                         ui->actionShow_Band_Heartbeats_and_ACKs->isChecked());
    m_settings->setValue("TextVerticalSplitter",
                         ui->textVerticalSplitter->saveState());
    m_settings->setValue("TimeDrift", DriftingDateTime::drift());
    m_settings->setValue("ShowTooltips", ui->actionShow_Tooltips->isChecked());
    m_settings->setValue("ShowStatusbar", ui->statusBar->isVisible());
    m_settings->setValue("RXActivity", ui->textEditRX->toHtml());

    m_settings->endGroup();

    m_settings->beginGroup("Common");
    m_settings->setValue("Freq", freq());
    m_settings->setValue("SubMode", Varicode::JS8CallNormal); // always save Normal for JS8Call-Improved compat
#ifdef JS8_ENABLE_JTTY
    // [JTTY] SsSubMode keeps its shape (a speed every Subspace build
    // knows; an older build throws on 32). JTTY rides its own key.
    // While a JTTY frequency forces JTTY, the operator's own choice is
    // the stashed speed, so that is what is remembered.
    int const chosenMode = m_jttyFreqPrevSubmode >= 0 ? m_jttyFreqPrevSubmode
                                                      : m_nSubMode;
    m_settings->setValue("SsSubMode", chosenMode == Varicode::JS8CallJTTY
                                          ? int(Varicode::JS8CallNormal)
                                          : chosenMode);
    m_settings->setValue("SsJttyTxMode", chosenMode == Varicode::JS8CallJTTY);
    // [operator 2026-10-12] which of the two JTTY items: the MODE item
    // only when the operator chose it (not when a frequency forced it).
    // [audit M2] while a JTTY frequency forces JTTY mode, the choice
    // remembered is the one made before it
    m_settings->setValue("SsJttyMode", m_jttyFreqPrevSubmode >= 0
                                           ? m_jttyFreqPrevModeItem
                                           : ui->actionModeJTTY->isChecked());
#else
    m_settings->setValue("SsSubMode", m_nSubMode);
#endif
    m_settings->setValue("SubModeHB", ui->actionModeJS8HB->isChecked());
    m_settings->setValue("SubModeHBAck",
                         ui->actionHeartbeatAcknowledgements->isChecked());
    m_settings->setValue("SubModeMultiDecode",
                         ui->actionModeMultiDecoder->isChecked());
    // [BUILD 304] ARQ state intentionally NOT persisted. With the
    // opt-in-per-super-message + auto-disable design, persistence
    // doesn't make sense and the startup-restore path raced ahead
    // of m_chunkedArq construction (labels showed +ARQ but Manager
    // was off, so the first Send went out as plain non-ARQ).
    m_settings->setValue("DialFreq",
                         QVariant::fromValue(m_lastMonitoredFrequency));
    m_settings->setValue("OutAttenuation", ui->outAttenuation->value());
    m_settings->setValue("pwrBandTxMemory", m_pwrBandTxMemory);
    m_settings->setValue("pwrBandTuneMemory", m_pwrBandTuneMemory);
    m_settings->setValue("SortBy", QVariant(m_sortCache));
    m_settings->setValue("ShowColumns", QVariant(m_showColumnsCache));
    m_settings->setValue("ListBy", m_bandListBy); // [bandcall]
    m_settings->setValue("HBInterval", m_hbInterval);
    m_settings->setValue("CQInterval", m_cqInterval);

    // TODO: jsherer - need any other customizations?
    /*m_settings->setValue("PanelLeftGeometry",
    ui->tableWidgetRXAll->geometry());
    m_settings->setValue("PanelRightGeometry",
    ui->tableWidgetCalls->geometry()); m_settings->setValue("PanelTopGeometry",
    ui->extFreeTextMsg->geometry()); m_settings->setValue("PanelBottomGeometry",
    ui->extFreeTextMsgEdit->geometry());
    m_settings->setValue("PanelWaterfallGeometry",
    ui->bandHorizontalWidget->geometry());*/
    // m_settings->setValue("MainSplitter",
    // QVariant::fromValue(ui->mainSplitter->sizes()));

    m_settings->endGroup();

    auto now = DriftingDateTime::currentDateTimeUtc();
    int callsignAging = m_config.callsign_aging();

    m_settings->beginGroup("SsCallActivity");
    m_settings->remove(""); // remove all keys in current group
    foreach (auto cd, m_callActivity.values()) {
        if (cd.call.trimmed().isEmpty()) {
            continue;
        }
#ifdef JS8_ENABLE_JTTY
        // [audit D2, operator 2026-10-14] A station heard at JTTY SPEED
        // belongs in the list like any speed, but this flat group is
        // read by older builds, which do not know speed 32. It is saved
        // only in the per-entry snapshot, in "JttySpeedCalls".
        if (cd.submode == Varicode::JS8CallJTTY) {
            continue;
        }
#endif
        if (callsignAging &&
            cd.utcTimestamp.secsTo(now) / 60 >= callsignAging) {
            continue;
        }
        m_settings->setValue(
            cd.call.trimmed(),
            QVariantMap{
                {"snr", QVariant(cd.snr)},
                {"grid", QVariant(cd.grid)},
                {"dial", QVariant(cd.dial)},
                {"freq", QVariant(cd.offset)},
                {"tdrift", QVariant(cd.tdrift)},
#if CACHE_CALL_DATETIME_AS_STRINGS
                {"ackTimestamp",
                 QVariant(cd.ackTimestamp.toString("yyyy-MM-dd hh:mm:ss"))},
                {"utcTimestamp",
                 QVariant(cd.utcTimestamp.toString("yyyy-MM-dd hh:mm:ss"))},
#else
                {"ackTimestamp", QVariant(cd.ackTimestamp)},
                {"utcTimestamp", QVariant(cd.utcTimestamp)},
#endif
                {"submode", QVariant(cd.submode)},
            });
    }
    m_settings->endGroup();

    // [TODO #235 rule 5, 2026-09-19] PER-ENTRY persistence. The flat
    // RXActivity string and SsCallActivity group above are kept EXACTLY
    // as they were, for every older reader (stock JS8Call reads
    // RXActivity; earlier Subspace builds read SsCallActivity). The
    // per-entry snapshot lives in its own new group that no older build
    // reads: SsEntryActivity/<Hz>/Rx (pane HTML) and
    // SsEntryActivity/<Hz>/Calls/<call> (rows, same map shape as above).
    // The live pane and list are the CURRENT entry's snapshot when the
    // dial is on one; a non-entry dial persists nothing (rule 5). An
    // entry no longer in the frequency list is dropped here, which is
    // how "deleting an entry deletes its persisted context" is met.
    {
        // jttySpeed: -1 = every row, 0 = rows NOT heard at JTTY speed,
        // 1 = only rows heard at JTTY speed [audit D2]
        auto const writeCalls =
            [this, now, callsignAging](QMap<QString, CallDetail> const &calls,
                                       int jttySpeed = -1) {
                for (auto const &cd : calls) {
                    if (cd.call.trimmed().isEmpty())
                        continue;
                    if (jttySpeed >= 0 &&
                        (cd.submode == Varicode::JS8CallJTTY) != (jttySpeed == 1))
                        continue;
                    if (callsignAging &&
                        cd.utcTimestamp.secsTo(now) / 60 >= callsignAging)
                        continue;
                    m_settings->setValue(
                        cd.call.trimmed(),
                        QVariantMap{
                            {"snr", QVariant(cd.snr)},
                            {"grid", QVariant(cd.grid)},
                            {"dial", QVariant(cd.dial)},
                            {"freq", QVariant(cd.offset)},
                            {"tdrift", QVariant(cd.tdrift)},
                            {"ackTimestamp", QVariant(cd.ackTimestamp)},
                            {"utcTimestamp", QVariant(cd.utcTimestamp)},
                            {"submode", QVariant(cd.submode)},
                        });
                }
            };

        QSet<QString> keys;
        for (auto it = m_callActivityBandCache.cbegin();
             it != m_callActivityBandCache.cend(); ++it)
            keys.insert(it.key());
        for (auto it = m_rxTextBandCache.cbegin();
             it != m_rxTextBandCache.cend(); ++it)
            keys.insert(it.key());
        for (auto it = m_congestionRange.cbegin();
             it != m_congestionRange.cend(); ++it)
            keys.insert(it.key()); // [#261] learned range lives with the entry
        for (auto it = m_entryOffset.cbegin(); it != m_entryOffset.cend(); ++it)
            keys.insert(it.key()); // [entryoffset]
        if (!m_lastEntryKey.isEmpty())
            keys.insert(m_lastEntryKey);

        m_settings->beginGroup("SsEntryActivity");
        m_settings->remove("");
        int written = 0;
        for (auto const &key : keys) {
            if (standardEntryKey(key.toLongLong()).isEmpty())
                continue; // entry deleted: its context goes with it
            bool const live = (key == m_lastEntryKey);
            m_settings->beginGroup(key);
            m_settings->setValue("Rx", live ? ui->textEditRX->toHtml()
                                            : m_rxTextBandCache.value(key));
            if (auto const r = m_congestionRange.constFind(key);
                r != m_congestionRange.cend()) {
                m_settings->setValue("RangeLo", r->lo); // [#261]
                m_settings->setValue("RangeHi", r->hi);
                m_settings->setValue("RangeN", r->samples);
            }
            // [entryoffset] the live entry's offset is the one in use now
            if (live)
                m_settings->setValue("Offset", operatorOffset());
            else if (auto const o = m_entryOffset.constFind(key);
                     o != m_entryOffset.cend())
                m_settings->setValue("Offset", *o);
#ifdef JS8_ENABLE_JTTY
            // [audit D2, operator 2026-10-14] "Calls" keeps its shape for
            // older builds: no speed-32 row. A station heard at JTTY SPEED
            // in JS8 mode is saved in "JttySpeedCalls" beside it and
            // loaded back into the same list.
            m_settings->beginGroup("Calls");
            writeCalls(live ? m_callActivity
                            : m_callActivityBandCache.value(key), 0);
            m_settings->endGroup();
            m_settings->beginGroup("JttySpeedCalls");
            writeCalls(live ? m_callActivity
                            : m_callActivityBandCache.value(key), 1);
            m_settings->endGroup();
#else
            m_settings->beginGroup("Calls");
            writeCalls(live ? m_callActivity
                            : m_callActivityBandCache.value(key));
            m_settings->endGroup();
#endif
#ifdef JS8_ENABLE_JTTY
            // [JTTY step 3, operator 2026-10-12] the JTTY stations in
            // their OWN subgroup: an older build reading "Calls" would
            // throw on speed 32, and never looks here.
            m_settings->beginGroup("JttyCalls");
            writeCalls(live ? m_jttyCallActivity
                            : m_jttyCallActivityBandCache.value(key));
            m_settings->endGroup();
#endif
            m_settings->endGroup();
            ++written;
        }
        m_settings->endGroup();
        qWarning() << "[ENTRY] persisted" << written << "entry snapshot(s)"
                   << "live entry" << (m_lastEntryKey.isEmpty()
                                           ? QStringLiteral("off-entry")
                                           : m_lastEntryKey);
    }
}

//---------------------------------------------------------- readSettings()
void UI_Constructor::readSettings() {
    m_settings->beginGroup("UI_Constructor");
    ensureMessageDock();
    // [#207 waitopts] Response-wait mode + per-metric thresholds.
    m_reachWaitMode =
        qBound(0, m_settings->value("ReachWaitMode", 1).toInt(), 3);
    m_reachBusyThreshold = qBound(
        1, m_settings->value("ReachBusyThreshold", 7).toInt(), 10);
    m_reachBusyThresholdPskr = qBound(
        1, m_settings->value("ReachBusyThresholdPskr", 7).toInt(),
        10);
    setMinimumSize(800, 400);
    restoreGeometry(
        m_settings->value("geometry", saveGeometry()).toByteArray());
    JS8::rescueOffScreen(this); // [#246]
    setMinimumSize(800, 400);

    m_geometryNoControls =
        m_settings->value("geometryNoControls", saveGeometry()).toByteArray();
    restoreState(m_settings->value("state", saveState()).toByteArray());

    auto mainSplitterState = m_settings->value("MainSplitter").toByteArray();
    if (!mainSplitterState.isEmpty()) {
        ui->mainSplitter->restoreState(mainSplitterState);
    }
    auto horizontalState =
        m_settings->value("TextHorizontalSplitter").toByteArray();
    if (!horizontalState.isEmpty()) {
        ui->textHorizontalSplitter->restoreState(horizontalState);
        auto hsizes = ui->textHorizontalSplitter->sizes();

        ui->tableWidgetRXAll->setVisible(hsizes.at(0) > 0);
        ui->tableWidgetCalls->setVisible(hsizes.at(2) > 0);
    }

    m_bandActivityWasVisible =
        m_settings->value("BandActivityVisible", true).toBool();
    ui->tableWidgetRXAll->setVisible(m_bandActivityWasVisible);

    auto verticalState =
        m_settings->value("TextVerticalSplitter").toByteArray();
    if (!verticalState.isEmpty()) {
        ui->textVerticalSplitter->restoreState(verticalState);
    }
    {
        int savedDrift = m_settings->value("TimeDrift", 0).toInt();
        setDrift(savedDrift);
    }
    ui->actionShow_Waterfall_Controls->setChecked(
        m_wideGraph->controlsVisible());
    ui->actionShow_Waterfall_Time_Drift_Controls->setChecked(
        m_wideGraph->timeControlsVisible());
    ui->actionShow_Tooltips->setChecked(
        m_settings->value("ShowTooltips", true).toBool());
    ui->actionShow_Statusbar->setChecked(
        m_settings->value("ShowStatusbar", true).toBool());
    ui->statusBar->setVisible(ui->actionShow_Statusbar->isChecked());
    // [TODO #235 rule 5] the conversation pane is no longer filled here
    // from the flat RXActivity string: it belongs to the entry it was
    // saved on, and is restored by the first entry transition. See the
    // SsEntryActivity block below.
    ui->textEditRX->clear();
    ui->actionShow_Band_Heartbeats_and_ACKs->setChecked(
        m_settings->value("BandHBActivityVisible", true).toBool());
    m_settings->endGroup();

    m_settings->beginGroup("Common");

    // set the frequency offset
    setFreqOffsetForRestore(
        m_settings->value("Freq", Default::FREQUENCY).toInt(), false); // XXX

    setSubmode(m_settings->value("SsSubMode", Default::SUBMODE).toInt());
#ifdef JS8_ENABLE_JTTY
    if (m_settings->value("SsJttyTxMode", false).toBool()) {
        // checked first so setSubmode picks the MODE item, else the
        // "JS8 (JTTY ...)" speed item
        if (m_settings->value("SsJttyMode", false).toBool())
            ui->actionModeJTTY->setChecked(true);
        setSubmode(Varicode::JS8CallJTTY);
    }
#endif
    ui->actionModeJS8HB->setChecked(
        m_settings->value("SubModeHB", false).toBool());
    ui->actionHeartbeatAcknowledgements->setChecked(
        m_settings->value("SubModeHBAck", false).toBool());
    ui->actionModeMultiDecoder->setChecked(
        m_settings->value("SubModeMultiDecode", true).toBool());
    // [BUILD 304] ARQ always starts OFF. Opt-in per super-message via
    // the menu action or manual toggle. Not persisted (see save site).
    ui->actionModeReplicatorProtocol->setChecked(false);

    m_lastMonitoredFrequency =
        m_settings
            ->value("DialFreq",
                    QVariant::fromValue<Frequency>(Default::DIAL_FREQUENCY))
            .value<Frequency>();
    setFreq(0); // ensure a change is signaled
    setFreq(m_settings->value("Freq", Default::FREQUENCY).toInt());
    // setup initial value of tx attenuator
    m_block_pwr_tooltip = true;
    ui->outAttenuation->setValue(
        m_settings->value("OutAttenuation", 0).toInt());
    m_block_pwr_tooltip = false;
    m_pwrBandTxMemory = m_settings->value("pwrBandTxMemory").toHash();
    m_pwrBandTuneMemory = m_settings->value("pwrBandTuneMemory").toHash();

    m_sortCache = m_settings->value("SortBy").toMap();
    m_showColumnsCache = m_settings->value("ShowColumns").toMap();
    m_bandListBy =
        m_settings->value("ListBy", "offset").toString(); // [bandcall]
    m_hbInterval = m_settings->value("HBInterval", 0).toInt();
    m_cqInterval = m_settings->value("CQInterval", 0).toInt();

    // TODO: jsherer - any other customizations?
    // ui->mainSplitter->setSizes(m_settings->value("MainSplitter",
    // QVariant::fromValue(ui->mainSplitter->sizes())).value<QList<int> >());
    // ui->tableWidgetRXAll->restoreGeometry(m_settings->value("PanelLeftGeometry",
    // ui->tableWidgetRXAll->saveGeometry()).toByteArray());
    // ui->tableWidgetCalls->restoreGeometry(m_settings->value("PanelRightGeometry",
    // ui->tableWidgetCalls->saveGeometry()).toByteArray());
    // ui->extFreeTextMsg->setGeometry( m_settings->value("PanelTopGeometry",
    // ui->extFreeTextMsg->geometry()).toRect());
    // ui->extFreeTextMsgEdit->setGeometry(
    // m_settings->value("PanelBottomGeometry",
    // ui->extFreeTextMsgEdit->geometry()).toRect());
    // ui->bandHorizontalWidget->setGeometry(
    // m_settings->value("PanelWaterfallGeometry",
    // ui->bandHorizontalWidget->geometry()).toRect()); qCDebug(mainwindow_js8)
    // << m_settings->value("PanelTopGeometry") << ui->extFreeTextMsg;

    setTextEditStyle(ui->textEditRX, m_config.color_rx_foreground(),
                     m_config.color_rx_background(), m_config.rx_text_font());
    setTextEditStyle(
        ui->extFreeTextMsgEdit, m_config.color_compose_foreground(),
        m_config.color_compose_background(), m_config.compose_text_font());
    ui->extFreeTextMsgEdit->setFont(m_config.compose_text_font(),
                                    m_config.color_compose_foreground(),
                                    m_config.color_compose_background());

    m_settings->endGroup();

    // use these initialisation settings to tune the audio o/p buffer
    // size and audio thread priority
    m_settings->beginGroup("Tune");
    m_msAudioOutputBuffered = m_settings->value("Audio/OutputBufferMs").toInt();
    m_framesAudioInputBuffered =
        m_settings->value("Audio/InputBufferFrames", JS8_RX_SAMPLE_RATE / 10)
            .toInt();
    m_audioThreadPriority = static_cast<QThread::Priority>(
        m_settings->value("Audio/ThreadPriority", QThread::TimeCriticalPriority)
            .toInt() %
        8);
    m_notificationAudioThreadPriority = static_cast<QThread::Priority>(
        m_settings
            ->value("Audio/NotificationThreadPriority", QThread::LowPriority)
            .toInt() %
        8);
    m_decoderThreadPriority = static_cast<QThread::Priority>(
        m_settings->value("Audio/DecoderThreadPriority", QThread::HighPriority)
            .toInt() %
        8);
    m_networkThreadPriority = static_cast<QThread::Priority>(
        m_settings->value("Network/NetworkThreadPriority", QThread::LowPriority)
            .toInt() %
        8);
    m_settings->endGroup();

    // [TODO #235 rule 5, 2026-09-19] The saved activity is loaded into
    // the PER-ENTRY caches, never onto the live list or pane: the
    // first entry transition (updateCurrentBand, once the rig reports
    // its dial) restores the entry the dial is actually on, and a
    // start on a non-entry dial shows nothing. Before this, the whole
    // saved list and pane were put on screen against whatever dial
    // the rig came up on (legacy behaviour, stock JS8Call does the
    // same) -- garbage whenever the dial changed between exit and start.
    // [TODO #286, field 2026-10-31] Seed the per-call unread counts from
    // the inbox database at startup. They lived only in memory and had
    // no startup caller: the inbox panel's own first refresh fires
    // countsUpdated before ensureMessageDock has connected it, so every
    // count was zero after a restart and no station was flagged, bold
    // or pinned until a message arrived or the inbox was opened. Runs
    // before the restore below so the aging filter sees unread senders
    // as exempt on the first draw (upstream 4d9931d4 does the same).
    refreshInboxCounts();

    if (m_config.reset_activity()) {
        // NOOP
    } else {
        auto const readCall = [](QString const &call,
                                 QVariantMap const &values) {
            CallDetail cd = {};
            cd.call = call;
            cd.snr = values.value("snr", -64).toInt();
            cd.grid = values.value("grid", "").toString();
            cd.dial = values.value("dial", 0).toInt();
            cd.offset = values.value("freq", 0).toInt();
            cd.tdrift = values.value("tdrift", 0).toFloat();
            cd.ackTimestamp = values.value("ackTimestamp").toDateTime();
            cd.utcTimestamp = values.value("utcTimestamp").toDateTime();
            cd.submode =
                values.value("submode", Varicode::JS8CallNormal).toInt();
            return cd;
        };
        QString const myCall = m_config.my_callsign().trimmed();
        auto const admit = [&myCall](CallDetail const &cd) {
            // the same filters logCallActivity applies to a live row
            if (cd.call.trimmed().isEmpty() || cd.call.contains(">"))
                return false;
            return myCall.isEmpty() ||
                   cd.call.compare(myCall, Qt::CaseInsensitive) != 0;
        };

        int entries = 0, rows = 0, dropped = 0;
        if (m_settings->childGroups().contains("SsEntryActivity")) {
            // current format: one snapshot per entry
            m_settings->beginGroup("SsEntryActivity");
            for (auto const &key : m_settings->childGroups()) {
                if (standardEntryKey(key.toLongLong()).isEmpty()) {
                    ++dropped; // entry no longer in the frequency list
                    continue;
                }
                m_settings->beginGroup(key);
                m_rxTextBandCache[key] = m_settings->value("Rx").toString();
                if (m_settings->contains("RangeLo")) // [#261]
                    m_congestionRange[key] = {
                        m_settings->value("RangeLo").toInt(),
                        m_settings->value("RangeHi").toInt(),
                        m_settings->value("RangeN").toInt()};
                if (m_settings->contains("Offset")) // [entryoffset]
                    m_entryOffset[key] = m_settings->value("Offset").toInt();
                m_settings->beginGroup("Calls");
                for (auto const &call : m_settings->allKeys()) {
                    auto cd = readCall(call, m_settings->value(call).toMap());
                    if (!admit(cd))
                        continue;
                    m_callActivityBandCache[key][cd.call] = cd;
                    ++rows;
                }
                m_settings->endGroup();
#ifdef JS8_ENABLE_JTTY
                // [audit D2] stations heard at JTTY speed in JS8 mode:
                // the same list as "Calls", saved apart for older builds
                m_settings->beginGroup("JttySpeedCalls");
                for (auto const &call : m_settings->allKeys()) {
                    auto cd = readCall(call, m_settings->value(call).toMap());
                    if (!admit(cd))
                        continue;
                    cd.submode = Varicode::JS8CallJTTY;
                    m_callActivityBandCache[key][cd.call] = cd;
                    ++rows;
                }
                m_settings->endGroup();
                m_settings->beginGroup("JttyCalls"); // [JTTY step 3]
                for (auto const &call : m_settings->allKeys()) {
                    auto cd = readCall(call, m_settings->value(call).toMap());
                    if (!admit(cd))
                        continue;
                    cd.submode = Varicode::JS8CallJTTY;
                    m_jttyCallActivityBandCache[key][cd.call] = cd;
                    ++rows;
                }
                m_settings->endGroup();
#endif
                m_settings->endGroup();
                ++entries;
            }
            m_settings->endGroup();
        } else {
            // older format (488 and earlier, and the one-time migration
            // from stock's [CallActivity]): one flat list. Each row
            // carries the dial it was heard on, so route it to that
            // entry; the pane has no dial, so it goes to the entry of
            // the dial saved at exit (Common/DialFreq). Rows from a
            // non-entry dial are dropped: nothing to restore them to.
            QString readGroup = "SsCallActivity";
            if (!m_settings->childGroups().contains("SsCallActivity") &&
                m_settings->childGroups().contains("CallActivity")) {
                readGroup = "CallActivity";
            }
            m_settings->beginGroup(readGroup);
            for (auto const &call : m_settings->allKeys()) {
                auto cd = readCall(call, m_settings->value(call).toMap());
                if (!admit(cd))
                    continue;
                QString const key = standardEntryKey(cd.dial);
                if (key.isEmpty()) {
                    ++dropped;
                    continue;
                }
                m_callActivityBandCache[key][cd.call] = cd;
                ++rows;
            }
            m_settings->endGroup();
            QString const paneKey = standardEntryKey(m_lastMonitoredFrequency);
            auto const html =
                m_settings->value("UI_Constructor/RXActivity", "").toString();
            if (!paneKey.isEmpty() && !html.isEmpty())
                m_rxTextBandCache[paneKey] = html;
            entries = m_callActivityBandCache.size();
        }
        qWarning() << "[ENTRY] loaded" << rows << "saved call(s) into"
                   << entries << "entry cache(s)," << dropped
                   << "dropped (no entry)";

        // Always delete [CallActivity] to prevent JS8Call-Improved crashes
        if (m_settings->childGroups().contains("CallActivity")) {
            m_settings->beginGroup("CallActivity");
            m_settings->remove("");
            m_settings->endGroup();
        }
    }

    QTimer::singleShot(0, this, [this]{
        if (!messageDock_) return;

        // If restoreState made it floating, force Qt to recreate the floating window.
        if (messageDock_->isFloating() && messageDock_->isVisible()) {
            messageDock_->setFloating(false);
            messageDock_->setFloating(true);

            messageDock_->show();
            messageDock_->raise();
        }
    });

    m_settings_read = true;
}

void UI_Constructor::set_application_font(QFont const &font) {
    qApp->setFont(font);
    // set font in the application style sheet as well in case it has
    // been modified in the style sheet which has priority
    qApp->setStyleSheet(qApp->styleSheet() + "* {" + font_as_stylesheet(font) +
                        '}');
    for (auto &widget : qApp->topLevelWidgets()) {
        widget->updateGeometry();
    }
}

void dataSink(); // JS8_Mainwindow/dataSink.cpp

void UI_Constructor::showSoundInError(const QString &errorMsg) {
    JS8MessageBox::critical_message(this, tr("Error in Sound Input"), errorMsg);
}

void UI_Constructor::showSoundOutError(const QString &errorMsg) {
    JS8MessageBox::critical_message(this, tr("Error in Sound Output"),
                                    errorMsg);
}

// [TODO #113 2026-07-23] Configured audio device missing → miniaudio
// opened the system default instead. Warning, not critical: the device
// selection is deliberately NOT invalidated (operator decision) so a
// re-plug can just work without re-picking in the system mixer.
void UI_Constructor::showSoundInDeviceFallback(const QString &msg) {
    JS8MessageBox::warning_message(this, tr("Audio Input Device Changed"),
                                   msg);
}

void UI_Constructor::showSoundOutDeviceFallback(const QString &msg) {
    JS8MessageBox::warning_message(this, tr("Audio Output Device Changed"),
                                   msg);
}

void UI_Constructor::showStatusMessage(const QString &statusMsg) {
    statusBar()->showMessage(statusMsg, 5000);
}

void UI_Constructor::on_menuModeJS8_aboutToShow() {
    // Two-tier gate, mirrors the periodic-poll logic:
    //   canChangeSpeed — speed-mode actions stay usable BETWEEN
    //     chunks during an ARQ session (operator can adapt to
    //     changing band conditions mid-super-message).
    //   canChangeMode — ARQ toggle action stays locked for the full
    //     session (flipping ARQ mid-protocol breaks the state
    //     machine).
    // [RX-SIDE NO-LOCK 2026-06-10] arqBusy uses hasActiveTxSession()
    // — fires only when WE are sending an ARQ super-msg, NOT when
    // we are receiving one. Receiver-side menus stay usable mid-RX
    // (operator can keep working while chunks arrive).
    // [BUILD 343.3 rxLock] Speed/mode also lock during an active V3
    // RECEIVE (operator decision 2026-07-20, revising the RX-SIDE
    // NO-LOCK call of 2026-06-10 — the V3 receiver keys ACKs and a
    // mode switch mid-collect kills the transfer).
    bool const arqRxBusy =
        m_chunkedArq && m_chunkedArq->hasActiveRxWindow();
    bool const arqBusy =
        (m_chunkedArq && m_chunkedArq->hasActiveTxSession()) || arqRxBusy;
    // [BUILD 342.22 v3SpeedLock] m_nativeBinaryTxActive locks speed
    // for the FULL V3 native session — including the idle gaps
    // between chunks where the plain TX checks release. V2 keeps its
    // mid-session speed freedom (text chunks re-encode per mode and
    // the receiver auto-follows); V3 binary frames exist ONLY in the
    // Subspace transport, so a mid-session switch kills the transfer.
    // [TODO #112] Single definition — see canChangeSpeedNow(). This
    // site previously omitted the !m_tune term the other one had.
    bool const canChangeSpeed = canChangeSpeedNow();
    bool const canChangeMode = canChangeSpeed && !arqBusy;
    // [JTTY] on a JTTY frequency only JTTY is selectable
    bool const speedFree = canChangeSpeed && !onJttyFrequency();
    ui->actionModeJS8Normal->setEnabled(speedFree);
    ui->actionModeJS8Fast->setEnabled(speedFree);
    ui->actionModeJS8Turbo->setEnabled(speedFree);
    ui->actionModeJS8Slow->setEnabled(speedFree);
    ui->actionModeJS8Ultra->setEnabled(speedFree);
#ifdef JS8_ENABLE_FT2
    ui->actionModeFT2->setEnabled(speedFree);
#endif
#ifdef JS8_ENABLE_JTTY
    ui->actionModeJS8JTTY->setEnabled(speedFree); // a JS8 item
    // [operator 2026-10-12] JTTY MODE is selectable only where the
    // frequency does not decide it: a JS8+JTTY entry (a JTTY entry
    // forces it, every other frequency forces JS8 mode).
    ui->actionModeJTTY->setEnabled(canChangeSpeed &&
                                   (onJttyFrequency() || onSharedJttyFrequency()));
    // [operator 2026-10-15, amended] "Enable decoding of JTTY speed" is
    // shown wherever JS8 mode is possible -- a JS8-only, JS8+JTTY or
    // unlisted frequency -- on a station that is not MAGNET; hidden on a
    // JTTY frequency (always JTTY). DISABLED in JTTY mode (which always
    // decodes JTTY), its checked state kept for JS8 mode.
    if (m_actionJttyDecode) {
        m_actionJttyDecode->setVisible(!m_superSpotterSeen && !onJttyFrequency());
        m_actionJttyDecode->setEnabled(!jttyMode());
    }
    // [operator 2026-10-15] JTTY mode decodes no JS8 speeds for itself and
    // sends no auto-replies: "Enable simultaneous decoding" and "Enable
    // Autoreply" are disabled there, their checked state kept for JS8 mode.
    ui->actionModeMultiDecoder->setEnabled(!jttyMode());
    ui->actionModeAutoreply->setEnabled(!jttyMode());
    // ARQ has no JTTY transport (a JTTY message never reaches the ARQ
    // engine), so the switch cannot be turned on while JTTY is selected.
    ui->actionModeReplicatorProtocol->setEnabled(
        canChangeMode && m_nSubMode != Varicode::JS8CallJTTY);
#else
    ui->actionModeReplicatorProtocol->setEnabled(canChangeMode);
#endif

    // dynamically replace the autoreply menu item text
    auto autoreplyText = ui->actionModeAutoreply->text();
    if (m_config.autoreply_confirmation() &&
        !autoreplyText.contains(" with Confirmation")) {
        autoreplyText.replace("Autoreply", "Autoreply with Confirmation");
        autoreplyText.replace("&AUTO", "&AUTO+CONF");
        ui->actionModeAutoreply->setText(autoreplyText);
    } else if (!m_config.autoreply_confirmation() &&
               autoreplyText.contains(" with Confirmation")) {
        autoreplyText.replace(" with Confirmation", "");
        autoreplyText.replace("+CONF", "");
        ui->actionModeAutoreply->setText(autoreplyText);
    }
}

void UI_Constructor::on_menuControl_aboutToShow() {
    auto freqMenu = new QMenu(this->menuBar());
    buildFrequencyMenu(freqMenu);
    ui->actionSetFrequency->setMenu(freqMenu);

    auto heartbeatMenu = new QMenu(this->menuBar());
    buildHeartbeatMenu(heartbeatMenu);
    ui->actionHeartbeat->setMenu(heartbeatMenu);

    auto cqMenu = new QMenu(this->menuBar());
    buildCQMenu(cqMenu);
    ui->actionCQ->setMenu(cqMenu);

    ui->actionEnable_Monitor_RX->setChecked(ui->monitorButton->isChecked());
    ui->actionEnable_Transmitter_TX->setChecked(
        ui->monitorTxButton->isChecked());
    ui->actionEnable_Reporting_SPOT->setChecked(ui->spotButton->isChecked());
    ui->actionEnable_Tuning_Tone_TUNE->setChecked(ui->tuneButton->isChecked());
}

void UI_Constructor::on_actionUser_Guide_triggered() {
    // [BUILD 338] "Basic JS8 Operation" — video walkthrough replaced
    // the legacy User Guide PDF (Andy 2026-07-16).
    QDesktopServices::openUrl(
        QUrl("https://www.youtube.com/watch?v=PV-BNN3adxU"));
}

// [BUILD 338] "Subspace Edition Guide" — curated how-to index. Each
// row: description + clickable link to the groups.io walkthrough.
// Modeless so the operator can follow a link and keep the list open.
void UI_Constructor::on_actionSubspace_Guide_triggered() {
    // [operator 2026-10-25] notMagnet: not listed on a MAGNET station (no
    // JTTY there). [operator 2026-11-09] the phone remote is listed again:
    // MAGNET stations have it now
    struct Entry { char const *desc; char const *url; bool notMagnet = false; };
    static constexpr Entry kEntries[] = {
#ifdef JS8_ENABLE_JTTY
        // [operator 2026-10-14] at the top of the list
        {"How to use the JTTY conversational mode",
         "https://groups.io/g/Subspace/message/378", true},
#endif
        // [operator 2026-10-21] the phone remote (File > Phone remote)
        {"How to operate Subspace from your phone, at home and away",
         "https://groups.io/g/Subspace/message/404"},
        {"How to show one call sign per line in Band Activity",
         "https://groups.io/g/Subspace/message/352"},
        {"How to use Station Monitors",
         "https://groups.io/g/Subspace/message/345"},
        {"How to use the ARQ protocol",
         "https://groups.io/g/Subspace/message/190"},
        {"How to send a web link (URL)",
         "https://groups.io/g/Subspace/message/262"},
        {"How to start a QSO from the Spots Map",
         "https://groups.io/g/Subspace/message/259"},
        {"How to set up message relays by point-and-click on the "
         "Spots Map",
         "https://groups.io/g/Subspace/message/300"},
        {"How to send a message via tribbleNet mesh network "
         "('auto-route')",
         "https://groups.io/g/Subspace/message/325"},
        {"How to compose and transmit ICS-213 Forms",
         "https://groups.io/g/Subspace/message/318"},
        {"How to view ARQ transfers between other stations",
         "https://groups.io/g/Subspace/message/321"},
        {"How to use audio-visual HAIL and BELL",
         "https://groups.io/g/Subspace/message/217"},
        {"How to transfer a file",
         "https://groups.io/g/Subspace/message/212"},
        {"How to search for a call sign",
         "https://groups.io/g/Subspace/message/263"},
        {"How to relay a message using the ARQ protocol",
         "https://groups.io/g/Subspace/message/265"},
        {"How to compensate for QSB during an ARQ message send",
         "https://groups.io/g/Subspace/message/266"},
        {"How to use Subspace effectively on a non-standard band segment",
         "https://groups.io/g/Subspace/message/371"},
    };
    // [#216 guidelink 2026-09-18] The DESCRIPTION is the link; the URL
    // column is gone. A groups.io message number tells the reader
    // nothing, and showing both made every row twice as wide as it
    // needed to be.
    QString html = QStringLiteral(
        "<table cellspacing=\"0\" cellpadding=\"4\">");
    for (auto const &e : kEntries) {
        if (e.notMagnet && m_superSpotterSeen) continue;
        html += QStringLiteral("<tr><td><a href=\"%1\">%2</a></td></tr>")
                    .arg(QString::fromUtf8(e.url),
                         QString::fromUtf8(e.desc).toHtmlEscaped());
    }
    html += QStringLiteral("</table>");

    auto *box = new QMessageBox(this);
    box->setWindowTitle(tr("Subspace Edition Guide"));
    box->setTextFormat(Qt::RichText);
    box->setText(html);
    box->setIcon(QMessageBox::NoIcon);
    box->setStandardButtons(QMessageBox::Close);
    box->setWindowModality(Qt::NonModal);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->show();
}

void UI_Constructor::on_actionEnable_Monitor_RX_toggled(bool checked) {
    ui->monitorButton->setChecked(checked);
}

void UI_Constructor::on_actionEnable_Transmitter_TX_toggled(bool checked) {
    ui->monitorTxButton->setChecked(checked);
}

void UI_Constructor::on_actionEnable_Reporting_SPOT_toggled(bool checked) {
    ui->spotButton->setChecked(checked);
}

void UI_Constructor::on_actionEnable_Tuning_Tone_TUNE_toggled(bool checked) {
    ui->tuneButton->setChecked(checked);
    on_tuneButton_clicked(checked);
}

void UI_Constructor::on_menuWindow_aboutToShow() {
    ui->actionShow_Fullscreen->setChecked(
        (windowState() & Qt::WindowFullScreen) == Qt::WindowFullScreen);

    ui->actionShow_Statusbar->setChecked(ui->statusBar &&
                                         ui->statusBar->isVisible());

    auto hsizes = ui->textHorizontalSplitter->sizes();
    ui->actionShow_Band_Activity->setChecked(hsizes.at(0) > 0);
    ui->actionShow_Call_Activity->setChecked(hsizes.at(2) > 0);

    auto vsizes = ui->mainSplitter->sizes();
    ui->actionShow_Frequency_Clock->setChecked(vsizes.first() > 0);
    ui->actionShow_Waterfall->setChecked(vsizes.last() > 0);
    ui->actionShow_Waterfall_Controls->setChecked(
        ui->actionShow_Waterfall->isChecked() &&
        m_wideGraph->controlsVisible());
    ui->actionShow_Waterfall_Time_Drift_Controls->setChecked(
        ui->actionShow_Waterfall->isChecked() &&
        m_wideGraph->timeControlsVisible());

    QMenu *sortBandMenu = new QMenu(this->menuBar()); // ui->menuWindow);
    buildBandActivitySortByMenu(sortBandMenu);
    ui->actionSort_Band_Activity->setMenu(sortBandMenu);
    ui->actionSort_Band_Activity->setEnabled(
        ui->actionShow_Band_Activity->isChecked());

    // [bandcall3] View-menu twin of the header popup's "List by..."
    QMenu *listBandMenu = new QMenu(this->menuBar());
    buildBandActivityListByMenu(listBandMenu);
    ui->actionList_Band_Activity->setMenu(listBandMenu);
    ui->actionList_Band_Activity->setEnabled(
        ui->actionShow_Band_Activity->isChecked());

    QMenu *sortCallMenu = new QMenu(this->menuBar()); // ui->menuWindow);
    buildCallActivitySortByMenu(sortCallMenu);
    ui->actionSort_Call_Activity->setMenu(sortCallMenu);
    ui->actionSort_Call_Activity->setEnabled(
        ui->actionShow_Call_Activity->isChecked());

    QMenu *showBandMenu = new QMenu(this->menuBar()); // ui->menuWindow);
    buildShowColumnsMenu(showBandMenu, "band");
    ui->actionShow_Band_Activity_Columns->setMenu(showBandMenu);
    ui->actionShow_Band_Activity_Columns->setEnabled(
        ui->actionShow_Band_Activity->isChecked());

    QMenu *showCallMenu = new QMenu(this->menuBar()); // ui->menuWindow);
    buildShowColumnsMenu(showCallMenu, "call");
    ui->actionShow_Call_Activity_Columns->setMenu(showCallMenu);
    ui->actionShow_Call_Activity_Columns->setEnabled(
        ui->actionShow_Call_Activity->isChecked());

    // [operator 2026-10-20] ...and not in JTTY mode (no JS8 heartbeats or
    // ACKs there); the checked state is kept for JS8 mode
    ui->actionShow_Band_Heartbeats_and_ACKs->setEnabled(
        ui->actionShow_Band_Activity->isChecked()
#ifdef JS8_ENABLE_JTTY
        && !jttyMode()
#endif
    );
}

void UI_Constructor::on_actionFocus_Message_Receive_Area_triggered() {
    ui->textEditRX->setFocus();
}

void UI_Constructor::on_actionFocus_Message_Reply_Area_triggered() {
    ui->extFreeTextMsgEdit->setFocus();
}

void UI_Constructor::on_actionFocus_Band_Activity_Table_triggered() {
    ui->tableWidgetRXAll->setFocus();
}

void UI_Constructor::on_actionFocus_Call_Activity_Table_triggered() {
    ui->tableWidgetCalls->setFocus();
}

void UI_Constructor::on_actionClear_All_Activity_triggered() {
    clearActivity();
}

void UI_Constructor::on_actionClear_Band_Activity_triggered() {
    clearBandActivity();
}

void UI_Constructor::on_actionClear_RX_Activity_triggered() {
    clearRXActivity();
}

void UI_Constructor::on_actionClear_Call_Activity_triggered() {
    clearCallActivity();
}

void UI_Constructor::on_actionSetOffset_triggered() {
    bool ok = false;
    auto const currentFreq = freq();
    QString newFreq =
        QInputDialog::getText(this, tr("Set Frequency Offset"),
                              tr("Offset in Hz:"), QLineEdit::Normal,
                              QString("%1").arg(currentFreq), &ok)
            .toUpper()
            .trimmed();
    int offset = newFreq.toInt(&ok);
    if (!ok) {
        return;
    }

    setFreqOffsetForRestore(offset, false);
}

void UI_Constructor::on_actionShow_Fullscreen_triggered(bool checked) {
    auto state = windowState();
    if (checked) {
        state |= Qt::WindowFullScreen;
    } else {
        state &= ~Qt::WindowFullScreen;
    }
    setWindowState(state);
}

void UI_Constructor::on_actionShow_Statusbar_triggered(bool checked) {
    if (!ui->statusBar) {
        return;
    }

    ui->statusBar->setVisible(checked);
}

void UI_Constructor::on_actionShow_Frequency_Clock_triggered(bool checked) {
    auto vsizes = ui->mainSplitter->sizes();
    vsizes[0] = checked ? ui->logHorizontalWidget->minimumHeight() : 0;
    ui->logHorizontalWidget->setVisible(checked);
    ui->mainSplitter->setSizes(vsizes);
}

void UI_Constructor::on_actionShow_Band_Activity_triggered(bool checked) {
    auto hsizes = ui->textHorizontalSplitter->sizes();

    if (m_bandActivityWidth == 0) {
        m_bandActivityWidth = ui->textHorizontalSplitter->width() / 4;
    }

    if (m_callActivityWidth == 0) {
        m_callActivityWidth = ui->textHorizontalSplitter->width() / 4;
    }

    if (m_textActivityWidth == 0) {
        m_textActivityWidth = ui->textHorizontalSplitter->width() / 2;
    }

    if (checked) {
        hsizes[0] = m_bandActivityWidth;
        hsizes[1] = m_textActivityWidth;
        if (hsizes[2])
            hsizes[2] = m_callActivityWidth;

    } else {
        if (hsizes[0])
            m_bandActivityWidth = hsizes[0];
        if (hsizes[1])
            m_textActivityWidth = hsizes[1];
        if (hsizes[2])
            m_callActivityWidth = hsizes[2];
        hsizes[0] = 0;
    }

    ui->textHorizontalSplitter->setSizes(hsizes);
    ui->tableWidgetRXAll->setVisible(checked);
    m_bandActivityWasVisible = checked;
}

void UI_Constructor::on_actionShow_Band_Heartbeats_and_ACKs_triggered(bool) {
    displayBandActivity();
}

void UI_Constructor::on_actionShow_Call_Activity_triggered(bool checked) {
    auto hsizes = ui->textHorizontalSplitter->sizes();

    if (m_bandActivityWidth == 0) {
        m_bandActivityWidth = ui->textHorizontalSplitter->width() / 4;
    }

    if (m_callActivityWidth == 0) {
        m_callActivityWidth = ui->textHorizontalSplitter->width() / 4;
    }

    if (m_textActivityWidth == 0) {
        m_textActivityWidth = ui->textHorizontalSplitter->width() / 2;
    }

    if (checked) {
        if (hsizes[0])
            hsizes[0] = m_bandActivityWidth;
        hsizes[1] = m_textActivityWidth;
        hsizes[2] = m_callActivityWidth;

    } else {
        if (hsizes[0])
            m_bandActivityWidth = hsizes[0];
        if (hsizes[1])
            m_textActivityWidth = hsizes[1];
        if (hsizes[2])
            m_callActivityWidth = hsizes[2];
        hsizes[2] = 0;
    }

    ui->textHorizontalSplitter->setSizes(hsizes);
    ui->tableWidgetCalls->setVisible(checked);
}

void UI_Constructor::on_actionShow_Waterfall_triggered(bool checked) {
    auto vsizes = ui->mainSplitter->sizes();

    if (m_waterfallHeight == 0) {
        m_waterfallHeight = ui->mainSplitter->height() / 4;
    }

    if (checked) {
        vsizes[vsizes.length() - 1] = m_waterfallHeight;

    } else {
        m_waterfallHeight = vsizes[vsizes.length() - 1];
        vsizes[1] += m_waterfallHeight;
        vsizes[vsizes.length() - 1] = 0;
    }

    ui->mainSplitter->setSizes(vsizes);
    ui->bandHorizontalWidget->setVisible(checked);
}

// [#153] ARQ Monitor toggle — window open = monitoring on.
void UI_Constructor::on_actionShow_ARQ_Monitor_triggered(bool checked) {
    if (checked) {
        m_arqMonitorWindow->show();
        m_arqMonitorWindow->raise();
        m_arqMonitorWindow->activateWindow();
    } else {
        m_arqMonitorWindow->userClose();
    }
}

void UI_Constructor::on_actionShow_Spots_Map_triggered(bool checked) {
    if (checked) {
        m_spotMapWindow->setBand(m_lastBand);
        m_spotMapWindow->show();
        m_spotMapWindow->raise();
        m_spotMapWindow->activateWindow();
    } else {
        m_spotMapWindow->userClose(); // [visrace] user intent
    }
}

// [#269 2026-09-21, operator] The MAP button, between LOG and TUNE.
// Always OPENS and raises -- it is a push button, not a toggle, so a
// second click on a buried window brings it forward instead of
// closing it. Routed through the menu action's own handler, and the
// menu item's check state is kept in step, so there is one code path
// that opens this window.
void UI_Constructor::on_mapButton_clicked() {
    if (ui->actionShow_Spots_Map)
        ui->actionShow_Spots_Map->setChecked(true);
    on_actionShow_Spots_Map_triggered(true);
}

void UI_Constructor::on_actionShow_Waterfall_Controls_triggered(bool checked) {
    m_wideGraph->setControlsVisible(checked);
    if (checked && !ui->bandHorizontalWidget->isVisible()) {
        on_actionShow_Waterfall_triggered(checked);
    }
}

void UI_Constructor::on_actionShow_Waterfall_Time_Drift_Controls_triggered(
    bool checked) {
    m_wideGraph->setTimeControlsVisible(checked);
    if (checked && !ui->bandHorizontalWidget->isVisible()) {
        on_actionShow_Waterfall_triggered(checked);
    }
}

void UI_Constructor::on_actionReset_Window_Sizes_triggered() {
    // auto size = this->centralWidget()->size();

    ui->mainSplitter->setSizes({ui->logHorizontalWidget->minimumHeight(),
                                ui->mainSplitter->height() / 2,
                                ui->macroHorizonalWidget->minimumHeight(),
                                ui->mainSplitter->height() / 4});

    ui->textHorizontalSplitter->setSizes(
        {ui->textHorizontalSplitter->width() / 4,
         ui->textHorizontalSplitter->width() / 2,
         ui->textHorizontalSplitter->width() / 4});

    ui->textVerticalSplitter->setSizes(
        {ui->textVerticalSplitter->height() / 2,
         ui->textVerticalSplitter->height() / 2});
}

void UI_Constructor::on_actionSettings_triggered() { openSettings(); }

void UI_Constructor::openSettings(int tab) {
    m_config.select_tab(tab);

    // things that might change that we need know about
    auto callsign = m_config.my_callsign();
    auto my_grid = m_config.my_grid();
    auto spot_on = m_config.spot_to_reporting_networks();
    if (QDialog::Accepted == m_config.exec()) {
        if (m_config.my_callsign() != callsign) {
            m_baseCall = Radio::base_callsign(m_config.my_callsign());
            // [TODO #50 FIX 2026-06-10 build 235]
            // Refresh ChunkedArqManager's cached callsign so outgoing
            // ARQ super-msg frames carry the NEW callsign in the
            // <FROM>: field. Without this, frames continue carrying
            // the stale (startup-time) callsign until app restart —
            // on-air identity mismatch.
            //
            // FULL callsign (includes /P, /M, /MM etc.) per
            // feedback_callsign_preserve_affixes. NOT base_callsign().
            //
            // Also halt any in-flight ARQ sessions: changing on-air
            // identity mid-transmission is operator-unfriendly and
            // would leave receivers confused (the first N chunks were
            // marked from old callsign; the rest from new). Operator
            // should re-send after settling on a callsign.
            if (m_chunkedArq) {
                if (m_chunkedArq->hasActiveSession()) {
                    qWarning() << "[ARQ] halting in-flight session(s) "
                                  "on callsign change from"
                               << callsign << "to"
                               << m_config.my_callsign();
                    m_chunkedArq->haltAll();
                }
                // [2026-07-23 negophase] A transfer parked on QUERY
                // ARQ? is the same hazard: the query went out under
                // the OLD callsign, so any reply is addressed to a
                // station we no longer are. Same terminal as Halt.
                abortCapabilityNegotiation("callsign change");
                m_chunkedArq->setMyCall(
                    m_config.my_callsign().trimmed());
            }
        }
        if (m_config.my_callsign() != callsign ||
            m_config.my_grid() != my_grid) {
            statusUpdate();
            // Spots Map: caches and subscription are keyed to the
            // station — clear and resubscribe.
            m_spotMapWindow->setStation(m_config.my_callsign(),
                                        m_config.my_grid());
        }
        // [units] Repaint the Spots Map on EVERY settings accept so a
        // distance-units change (miles/km) shows immediately — the map
        // reads m_config->miles() at paint time.
        if (m_spotMapWindow)
            m_spotMapWindow->configRefresh();

#ifdef JS8_ENABLE_JTTY
        // [audit M4, operator 2026-10-14] The current frequency's kind
        // may have been edited (JS8 -> JTTY, JS8+JTTY -> JS8, ...): the
        // transition decides from the list, not from a dial change, and
        // is idempotent. Before, it ran only when the dial moved, so an
        // edit left JTTY rules at a JS8 speed, or JTTY mode on a JS8
        // frequency, until the next retune.
        applyJttyModeTransition();
#endif

        enable_DXCC_entity(m_config.DXCC()); // sets text window proportions and
                                             // (re)inits the logbook

        prepareApi();
        prepareSpotting();

        // this will close the connection to PSKReporter if it has been
        // disabled
        if (spot_on && !m_config.spot_to_reporting_networks()) {
            Q_EMIT pskReporterSendReport(true);
        }

        if (m_config.restart_audio_input() &&
            !m_config.audio_input_device().isNull()) {
            Q_EMIT startAudioInputStream(m_config.audio_input_device(),
                                         m_framesAudioInputBuffered, m_detector,
                                         m_config.audio_input_channel());
        }

        if (m_config.restart_audio_output() &&
            !m_config.audio_output_device().isNull()) {
            Q_EMIT initializeAudioOutputStream(
                m_config.audio_output_device(),
                AudioDevice::Mono == m_config.audio_output_channel() ? 1 : 2,
                m_msAudioOutputBuffered);
            // [TODO #108 keep-warm] Device changed → re-open the
            // stream into KeepAlive so the next TX stays warm.
            Q_EMIT warmStartAudioOutput(m_soundOutput,
                                        m_config.audio_output_channel());
        }
        if (m_config.restart_audio_input() || m_config.restart_audio_output()) {
            Q_EMIT watchAudioDevices(m_config.audio_input_device(),
                                     m_config.audio_output_device()); // [#335]
        }

        if (m_config.restart_notification_audio_output() &&
            !m_config.notification_audio_output_device().isNull()) {
            Q_EMIT initializeNotificationAudioOutputStream(
                m_config.notification_audio_output_device(),
                m_msAudioOutputBuffered);
        }

        displayDialFrequency();
        displayActivity(true);

        setup_status_bar();
        setupJS8();

        m_config.transceiver_online();

        setXIT(freq());

        m_opCall = m_config.opCall();
    }
}

void UI_Constructor::prepareApi() {
    // the udp api is prepared by default (always listening)

    // so, we just need to prepare the tcp api
    bool enabled = m_config.tcpEnabled();
    if (enabled) {
        emit apiSetMaxConnections(m_config.tcp_max_connections());
        emit apiSetServer(m_config.tcp_server_name(),
                          m_config.tcp_server_port());
        emit apiStartServer();
    } else {
        emit apiStopServer();
    }

    // [#291 restartfix] and the WSJT-X protocol client, for the same
    // reason and in the same place: this runs at startup and on every
    // settings accept.
    prepareWsjtxApi();
    applyRemoteSettings(); // [phone remote] same reason, same place
    // [operator 2026-10-25] the radio settings may now point at another
    // flrig: ask again whether it takes rig.reserve_ptt
    m_flrigReserveState = 0;
}

// [phone remote, operator 2026-10-21] The profile's SsRemote settings to
// the server: listening only when enabled AND a pass code exists -- there
// is no way to run it without one.
void UI_Constructor::applyRemoteSettings() {
    if (!m_remoteServer) return;
    m_settings->beginGroup(QStringLiteral("SsRemote"));
    bool const enabled = m_settings->value(QStringLiteral("Enabled"), false).toBool();
    quint16 const port = static_cast<quint16>(
        m_settings->value(QStringLiteral("Port"), RemoteServer::kDefaultPort).toUInt());
    QString const passcode = m_settings->value(QStringLiteral("Passcode")).toString();
    m_settings->endGroup();
    // [operator 2026-11-09] on a MAGNET station too (it was kept off there
    // from 2026-10-25; MAGNET asked for it)
    m_remoteEnabled = enabled && !passcode.isEmpty();
    m_remoteServer->configure(m_remoteEnabled, port, passcode);
}

void UI_Constructor::remoteNetworkMessage(Message const &message) {
    if (!m_remoteEnabled) return;
    // [phone remote] a phone operator is an operator: the idle watchdog
    // counts this as activity, as a key press on the desktop is
    resetIdleTimer();
    // [operator 2026-11-09] remember it: its reply goes to the phone only
    if (message.id() > 0) {
        m_phoneRequestIds.append(message.id());
        while (m_phoneRequestIds.size() > kPhoneRequestIds) m_phoneRequestIds.removeFirst();
    }
    networkMessage(message);
}

// [phone remote, operator 2026-10-21] What the phone shows is what the
// desktop shows, read from the same widgets -- one authority, so a JTTY
// line growing in place, a red "to me" row, a list-by-callsign
// attribution are on the phone exactly as on the screen. Sent whole
// (the visible tail), never as edits to keep in step.

// The conversation window's last lines (CHOSEN: 60, about two screens).
QVariantList UI_Constructor::remoteConversationTail() const {
    constexpr int kLines = 60;
    QVariantList lines;
    for (QTextBlock b = ui->textEditRX->document()->lastBlock();
         b.isValid() && lines.size() < kLines; b = b.previous()) {
        QString const text = b.text().trimmed();
        if (text.isEmpty()) continue; // the spacer between messages
        lines.prepend(QVariantMap{{"TEXT", text},
                                  {"TX", b.userState() == State::TX}});
    }
    return lines;
}

// The band activity rows as displayed (list by callsign or by offset).
QVariantList UI_Constructor::remoteBandTable() const {
    QVariantList rows;
    auto *t = ui->tableWidgetRXAll;
    auto const cell = [t](int r, int c) {
        auto *i = t->item(r, c);
        return i ? i->text().trimmed() : QString();
    };
    // [operator 2026-10-22] the phone shows a line's latest messages: up to
    // 10, or 300 characters, whichever comes first -- cut between messages
    // (the same per-message list the desktop tooltip reads). A single
    // newest message longer than 300, or a line without that list, keeps
    // its last 300 characters, from a word. "..." marks what was left off.
    auto const phoneText = [t, &cell](int r) {
        constexpr int kMessages = 10, kChars = 300;
        auto const tail = [](QString s) {
            if (s.size() <= kChars) return s;
            s = s.right(kChars);
            int const sp = s.indexOf(QLatin1Char(' '));
            return QStringLiteral("… ") + (sp > 0 ? s.mid(sp + 1) : s);
        };
        QVariantList const msgs =
            t->item(r, BAMessage) ? t->item(r, BAMessage)->data(Qt::UserRole + 1).toList()
                                  : QVariantList();
        QStringList kept;
        int chars = 0, used = 0;
        for (int i = msgs.size() - 1; i >= 0 && kept.size() < kMessages; --i, ++used) {
            QString const s = msgs.at(i).toMap().value(QStringLiteral("text")).toString().trimmed();
            if (s.isEmpty()) continue;
            int const add = s.size() + (kept.isEmpty() ? 0 : 1);
            if (!kept.isEmpty() && chars + add > kChars) break;
            kept.prepend(s);
            chars += add;
        }
        if (kept.size() == 1 && kept.first().size() > kChars) return tail(kept.first());
        if (!kept.isEmpty())
            return (used < msgs.size() ? QStringLiteral("… ") : QString()) +
                   kept.join(QLatin1Char(' '));
        return tail(cell(r, BAMessage));
    };
    for (int r = 0; r < t->rowCount(); ++r) {
        auto *ci = t->item(r, BACallsign);
        auto *oi = t->item(r, BAOffset);
        auto *ai = t->item(r, BAAge);
        rows.append(QVariantMap{
            {"CALL", ci ? ci->data(Qt::UserRole).toString() : QString()},
            {"OFFSET", oi ? oi->data(Qt::UserRole).toInt() : 0},
            {"AGE", cell(r, BAAge)},
            {"SNR", cell(r, BASnr)},
            {"SPEED", cell(r, BASpeed)},
            {"TEXT", phoneText(r)},
            {"TOME", ai && ai->data(Qt::UserRole + 1).toBool()},
            {"SELECTED", ci && ci->isSelected()},
        });
    }
    return rows;
}

// [operator 2026-10-21] JTTY mode: a selected station latches "Directed to"
// (called from selectCallsign, so every screen and route) -- by clicking
// the button, exactly as the operator would, so its own rules (address in
// the box, release on mode / frequency change) are unchanged. Nothing when
// already latched, for a group, or when the button is unavailable.
void UI_Constructor::jttyAutoLatchDirected() {
#ifdef JS8_ENABLE_JTTY
    if (!jttyMode() || callsignSelected().isEmpty() ||
        callsignSelected().startsWith(QLatin1Char('@')))
        return;
    updateButtonDisplay(); // enabled/checkable for the new selection
    auto *b = ui->queryButton;
    if (b->isCheckable() && !b->isChecked() && b->isEnabled() && b->isVisible()) {
        qWarning() << "[JTTY] Directed to latched on selecting" << callsignSelected();
        b->click();
    }
#endif
}

// The desktop buttons the phone may press (UI.ACTION), by name.
QAbstractButton *UI_Constructor::remoteButton(QString const &name) const {
    QHash<QString, QAbstractButton *> const map = {
        {QStringLiteral("send"), ui->startTxButton},
        {QStringLiteral("halt"), ui->stopTxButton},
        {QStringLiteral("txenable"), ui->monitorTxButton},
        {QStringLiteral("cq"), ui->cqMacroButton},
        {QStringLiteral("snr"), ui->snrMacroButton},
        {QStringLiteral("reply"), ui->replyMacroButton},
        {QStringLiteral("info"), ui->infoMacroButton},
        {QStringLiteral("status"), ui->statusMacroButton},
        {QStringLiteral("tu73"), ui->typingMacroButton}, // "TU 73" in JTTY mode
        {QStringLiteral("log"), ui->logQSOButton},
        {QStringLiteral("directed"), ui->queryButton},
        {QStringLiteral("deselect"), ui->deselectButton},
    };
    return map.value(name, nullptr);
}

// [holdtimeout] (re)start the hold's timer: a remote hold on TX enable
// (tx) or Autoreply lives kRemoteHoldMaxMs unless renewed.
void UI_Constructor::armRemoteHold(bool tx) {
    QTimer *&t = tx ? m_txHoldTimer : m_autoHoldTimer;
    if (!t) {
        t = new QTimer(this);
        t->setSingleShot(true);
        connect(t, &QTimer::timeout, this, [this, tx]() { expireRemoteHold(tx); });
    }
    t->start(kRemoteHoldMaxMs);
    qWarning() << "[REMOTE] hold armed:" << (tx ? "TX" : "Autoreply")
               << "for" << kRemoteHoldMaxMs / 1000 << "s";
}

// [holdtimeout] the hold ran out unrenewed: the switch goes back on by
// itself (setChecked, so it works while the button is greyed too), said
// in the log and the status bar, announced with EXPIRED true.
void UI_Constructor::expireRemoteHold(bool tx) {
    if (tx) {
        if (!m_txDisabledRemote || ui->monitorTxButton->isChecked()) return;
        qWarning() << "[TX-ENABLE] remote hold (" << m_txHoldReason << ") expired after"
                   << kRemoteHoldMaxMs / 1000 << "s, TX re-enabled";
        showStatusMessage(tr("Remote TX hold (%1) expired, TX re-enabled").arg(m_txHoldReason));
        m_txHoldExpired = true;
        ui->monitorTxButton->setChecked(true);
        m_txHoldExpired = false;
    } else {
        if (!m_autoDisabledRemote || ui->actionModeAutoreply->isChecked()) return;
        qWarning() << "[AUTOREPLY] remote hold (" << m_autoHoldReason << ") expired after"
                   << kRemoteHoldMaxMs / 1000 << "s, Autoreply re-enabled";
        showStatusMessage(tr("Remote Autoreply hold (%1) expired, Autoreply re-enabled").arg(m_autoHoldReason));
        m_autoHoldExpired = true;
        ui->actionModeAutoreply->setChecked(true);
        m_autoHoldExpired = false;
    }
}

// The top bar and the buttons' state.
QVariantMap UI_Constructor::remoteUiState() {
    QVariantMap buttons;
    for (QString const &n : {QStringLiteral("send"), QStringLiteral("halt"),
                             QStringLiteral("txenable"), QStringLiteral("cq"),
                             QStringLiteral("snr"), QStringLiteral("reply"),
                             QStringLiteral("info"), QStringLiteral("status"),
                             QStringLiteral("tu73"), QStringLiteral("log"),
                             QStringLiteral("directed"), QStringLiteral("deselect")})
        if (auto *b = remoteButton(n)) buttons.insert(n, b->isVisible() && b->isEnabled());
    // "log" needs a station to log
    if (callsignSelected().isEmpty()) buttons.insert(QStringLiteral("log"), false);
    // [operator 2026-10-21] AGN? and Repeat (not desktop buttons): idle
    // like the macro buttons; AGN? in JS8 mode needs a station to ask,
    // Repeat a previous message to bring back
    bool const idle = !isMessageQueuedForTransmit();
    buttons.insert(QStringLiteral("agn"),
                   idle && (jttyMode() || !callsignSelected().isEmpty()));
    buttons.insert(QStringLiteral("repeat"), idle && !m_lastTxMessage.isEmpty());
    // [operator 2026-10-21] JS8 mode: SNR? (the Directed-to menu's query,
    // which the desktop greys out for @ALLCALL) ...
    QString const sel = callsignSelected();
    buttons.insert(QStringLiteral("snrq"), !jttyMode() && idle && !sel.isEmpty() &&
                                               sel != QLatin1String("@ALLCALL"));
    // ... and with a GROUP selected the phone's CQ, Reply, SNR, AGN? and Log
    // are off (a group is not a contact to log)
    if (sel.startsWith(QLatin1Char('@')))
        for (auto const n : {"cq", "reply", "snr", "agn", "log"})
            buttons.insert(QString::fromLatin1(n), false);
    return QVariantMap{
        {"BUTTONS", buttons},
        {"TU73_TEXT", ui->typingMacroButton->text()}, // TU 73 / TYPING
        {"MODE", jttyMode() ? QStringLiteral("JTTY") : QStringLiteral("JS8")},
        {"SPEED", JS8::Submode::name(m_nSubMode)},
        {"DIAL", static_cast<quint64>(dialFrequency())},
        {"OFFSET", freq()},
        {"SELECTED", callsignSelected()},
        {"TX_ENABLED", ui->monitorTxButton->isChecked()},
        // [txquery] off on a remote command (UI.ACTION txenable), not a click
        {"TX_DISABLED_REMOTE", m_txDisabledRemote && !ui->monitorTxButton->isChecked()},
        // [autoset] the Autoreply switch and the same mark for it
        {"AUTOREPLY", ui->actionModeAutoreply->isChecked()},
        {"AUTO_DISABLED_REMOTE", m_autoDisabledRemote && !ui->actionModeAutoreply->isChecked()},
        {"TRANSMITTING", m_transmitting},
        // [operator 2026-10-24, TODO #316] the rig's transmit meters, the
        // second reading of this transmission; -1 = none (not read, no
        // meter on this rig, flrig, or not keyed)
        {"TX_POWER_W", m_rigState.ptt() ? m_rigState.tx_power_w() : -1.f},
        {"SWR", m_rigState.ptt() ? m_rigState.swr() : -1.f},
        // [operator 2026-10-21] a message waiting for its slot: Send is down
        {"QUEUED", ui->startTxButton->isChecked() && !m_transmitting},
        {"DIRECTED_LATCH", ui->queryButton->isCheckable() &&
                               ui->queryButton->isChecked()},
        {"BAND_BY_CALL", bandListByCall()},
        {"OUTGOING", ui->extFreeTextMsgEdit->toPlainText()},
    };
}

// [phone remote, operator 2026-11-09] the Message Inbox panel's list (all
// calls, newest first, Inbox::fetchForCall as the panel reads it), each
// field written as the panel's own column shows it: ID, TYPE (UNREAD shows
// the flag), DATE, FREQ, FROM (the relay path, "A via B"), TO, TEXT.
QVariantList UI_Constructor::remoteInbox() {
    Inbox inbox(inboxPath());
    if (!inbox.open()) return {};
    QVariantList items;
    for (auto const &[mid, msg] : inbox.fetchForCall(QStringLiteral("%"))) {
        auto const params = msg.params();
        auto const utc = params.value("UTC").toString();
        QDateTime const ts(QDate::fromString(utc.left(10), "yyyy-MM-dd"),
                           QTime::fromString(utc.mid(11), "HH:mm:ss"), QTimeZone::utc());
        auto segs = params.value("PATH").toString().split('>');
        std::reverse(segs.begin(), segs.end());
        auto const dial = (quint64)params.value("DIAL").toInt();
        items.append(QVariantMap{
            {"ID", mid},
            {"TYPE", msg.type()},
            {"DATE", ts.toString("ddd MMM d HH:mm:ss yyyy")},
            {"FREQ", QString("%1 MHz").arg(Radio::pretty_frequency_MHz_string(dial))},
            {"FROM", segs.join(" via ")},
            {"TO", params.value("TO").toString()},
            {"TEXT", params.value("TEXT").toString()},
        });
    }
    return items;
}

// Each pushed when it changed, at most every 250 ms (CHOSEN).
void UI_Constructor::remotePushChanged() {
    if (!m_remoteEnabled) return;
    if (!m_remotePushTimer) {
        m_remotePushTimer = new QTimer(this);
        m_remotePushTimer->setSingleShot(true);
        m_remotePushTimer->setInterval(250);
        connect(m_remotePushTimer, &QTimer::timeout, this, [this]() {
            auto const push = [this](QString const &type, QVariant const &v,
                                     QVariant &last, QString const &key) {
                if (v == last) return;
                last = v;
                // [operator 2026-11-09] the phone's screen: to the phone only
                if (m_remoteServer)
                    m_remoteServer->send(Message(type, QString(), {{"_ID", QVariant(-1)}, {key, v}}));
            };
            push("RX.TEXT.TAIL", remoteConversationTail(), m_remoteLastText, "LINES");
            push("RX.BAND.TABLE", remoteBandTable(), m_remoteLastBand, "ROWS");
            push("UI.STATE", remoteUiState(), m_remoteLastState, "STATE");
            // [operator 2026-11-09] the inbox only after it changed (the
            // panel's countsUpdated), not a database read every push
            if (m_remoteInboxDirty) {
                m_remoteInboxDirty = false;
                push("UI.INBOX", remoteInbox(), m_remoteLastInbox, "ITEMS");
            }
        });
    }
    if (!m_remotePushTimer->isActive()) m_remotePushTimer->start();
}

// [#291 restartfix] Bring the WSJT-X protocol client into line with the
// setting, creating or destroying it as needed. It used to be built only
// in UI_Constructor's constructor, inside
// `if (m_config.wsjtx_protocol_enabled())`, so enabling the protocol did
// nothing until the next launch: the emission sites all test
// `m_wsjtxMessageMapper && m_config.wsjtx_protocol_enabled()`, and a null
// mapper held that false however many decodes went by, with no warning
// anywhere. Field-diagnosed 2026-10-07 (eleven Normal decodes, not one
// packet on the wire, not even the 15 s heartbeat). Inherited from
// upstream 3.0.3, which still constructs it that way.
//
// The configuration-change connections live in the constructor and are
// made unconditionally, so they survive the client coming and going and
// each one null-checks it.
void UI_Constructor::prepareWsjtxApi() {
    bool const enabled = m_config.wsjtx_protocol_enabled();

    if (enabled && !m_wsjtxMessageClient) {
        m_wsjtxMessageClient = new WSJTXMessageClient{
            QApplication::applicationName(),
            QApplication::applicationVersion(),
            QString{}, // revision
            m_config.wsjtx_server_name(),
            m_config.wsjtx_server_port(),
            m_config.wsjtx_interface_names(),
            m_config.wsjtx_TTL(),
            this};
        m_wsjtxMessageClient->enable(m_config.wsjtx_accept_requests());
        m_wsjtxMessageMapper =
            new WSJTXMessageMapper(m_wsjtxMessageClient, this, this);
        qWarning() << "[WSJTX] protocol client started:"
                   << m_config.wsjtx_server_name()
                   << m_config.wsjtx_server_port()
                   << "accept_requests=" << m_config.wsjtx_accept_requests();
    } else if (!enabled && m_wsjtxMessageClient) {
        // The mapper holds the client, so it goes first. deleteLater
        // rather than delete: this can be reached from a settings accept
        // while the client has signals in flight.
        m_wsjtxMessageMapper->deleteLater();
        m_wsjtxMessageMapper = nullptr;
        m_wsjtxMessageClient->deleteLater();
        m_wsjtxMessageClient = nullptr;
        qWarning() << "[WSJTX] protocol client stopped";
    }

    // One authority for the shared-port decision, re-made whenever
    // either side can have changed. The native UDP JSON client has to be
    // silenced when WSJT-X occupies its host and port, and restored when
    // it does not -- including when WSJT-X has just been switched off,
    // which previously only happened via the enabled-changed handler.
    if (enabled && m_config.wsjtx_server_port() == m_config.udp_server_port() &&
        m_config.wsjtx_server_name() == m_config.udp_server_name()) {
        m_messageClient->set_server_port(0);
    } else {
        m_messageClient->set_server_port(m_config.udp_server_port());
    }
}

void UI_Constructor::prepareSpotting() {
    bool reportingEnabled = m_config.spot_to_reporting_networks();
    bool aprsEnabled = reportingEnabled &&
                       (m_config.spot_to_aprs() || m_config.spot_to_aprs_relay());

    if (reportingEnabled) {
        spotSetLocal();
        pskSetLocal();
        if (aprsEnabled) {
            aprsSetLocal();
            emit aprsClientSetSkipPercent(0.25);
            emit aprsClientSetServer(m_config.aprs_server_name(),
                                     m_config.aprs_server_port());
        }
        emit aprsClientSetIncomingRelayEnabled(
            aprsEnabled && m_config.spot_to_aprs_relay());
        emit aprsClientSetPaused(!aprsEnabled);
        ui->spotButton->setChecked(true);
    } else {
        emit aprsClientSetPaused(true);
        emit aprsClientSetIncomingRelayEnabled(false);
        ui->spotButton->setChecked(false);
    }
}

void UI_Constructor::on_spotButton_clicked(bool checked) {
    // 1. save setting
    m_config.set_spot_to_reporting_networks(checked);

    // 2. prepare
    prepareApi();
    prepareSpotting();
}

void UI_Constructor::on_monitorButton_clicked(bool checked) {
    if (!m_transmitting) {
        auto prior = m_monitoring;
        monitor(checked);
        if (checked && !prior) {
            if (m_config.monitor_last_used()) {
                // put rig back where it was when last in control
                setRig(m_lastMonitoredFrequency);
                setXIT(freq());
            }
            setFreq(freq()); // ensure FreqCal triggers
        }
        // Get Configuration in/out of strict split and mode checking
        Q_EMIT m_config.sync_transceiver(true, checked);
    } else {
        ui->monitorButton->setChecked(false); // disallow
    }
}

void UI_Constructor::monitor(bool state) {
    ui->monitorButton->setChecked(state);

    // make sure widegraph is running if we are monitoring, otherwise pause it.
    m_wideGraph->setPaused(!state);

    if (state) {
        if (!m_monitoring)
            Q_EMIT resumeAudioInputStream();
    } else {
        Q_EMIT suspendAudioInputStream();
    }
    m_monitoring = state;
}

void UI_Constructor::on_actionAbout_triggered() // Display "About"
{
    CAboutDlg{this}.exec();
}

void UI_Constructor::on_monitorButton_toggled(bool) {
    resetPushButtonToggleText(ui->monitorButton);
}

void UI_Constructor::on_monitorTxButton_toggled(bool checked) {
    resetPushButtonToggleText(ui->monitorTxButton);

    // [txquery/txset, operator 2026-10-28] off by a remote command (the
    // handler sets m_txEnableByRemote around its click) is remembered
    // for the status bar and the API; any other change clears it. Every
    // change is announced once as a TX.ENABLED event (_ID -1) so an
    // outside program (arbiter) sees the operator's override without
    // polling. The stuck-key guard (ensureCanTransmit) reaches here
    // twice for one change (setChecked, then a direct call): announced
    // once.
    // [#327 item 4, operator 2026-10-28] the operator wins: a click that
    // turns TX back on over a remote hold is applied as any click, logged
    // as an override, announced with OVERRIDE true (the holder is expected
    // to back off), and said in the status bar.
    bool const overridden = checked && m_txDisabledRemote && !m_txEnableByRemote && !m_txHoldExpired;
    m_txDisabledRemote = !checked && m_txEnableByRemote;
    if (m_txHoldTimer) m_txHoldTimer->stop(); // [holdtimeout] any change disarms
    if (m_txEnabledAnnounced != int(checked)) {
        m_txEnabledAnnounced = int(checked);
        qWarning() << "[TX-ENABLE]" << (checked ? "on" : "off")
                   << (m_txEnableByRemote ? "by remote command"
                       : m_txHoldExpired  ? "by hold timeout"
                                          : "by operator")
                   << (overridden ? QStringLiteral("overriding remote hold (%1)").arg(m_txHoldReason)
                                  : QString());
        if (overridden)
            showStatusMessage(tr("Remote TX hold (%1) overridden by operator").arg(m_txHoldReason));
        sendNetworkMessage("TX.ENABLED", "",
                           {{"_ID", QVariant(-1)},
                            {"ENABLED", checked},
                            {"REMOTE", m_txDisabledRemote},
                            {"REASON", m_txDisabledRemote ? m_txHoldReason : QString()},
                            {"OVERRIDE", overridden},
                            {"EXPIRED", m_txHoldExpired}});
        remotePushChanged();
    }

    if (!checked) {
        // [#253 txhalt 2026-09-17, operator ruling] Un-selecting TX is
        // a FULL operator halt, not the mechanical stop this used to
        // do. The mechanical stop deliberately preserves ARQ state, so
        // the current burst ended and the protocol's next chunk or ACK
        // keyed the radio again -- with the operator believing the
        // station was off the air. Same treatment as the Halt button,
        // which also clears ARQ sessions in BOTH directions, so a
        // receive session stops acknowledging too.
        haltAllOperator(QStringLiteral("TX un-selected"));
    }
}

void UI_Constructor::on_tuneButton_toggled(bool) {
    resetPushButtonToggleText(ui->tuneButton);
}

void UI_Constructor::on_spotButton_toggled(bool) {
    resetPushButtonToggleText(ui->spotButton);
}

void UI_Constructor::auto_tx_mode(bool state) {
    qCDebug(mainwindow_js8) << "auto_tx_mode(" << state << ")";
    m_auto = state;
    statusUpdate();
    if (state) {
        // Let us not wait until the next polling slot, but prepare transmission
        // now, even though that may waste a few CPU cycles through double work
        // that will be done soon anyway:
        prepareSending(DriftingDateTime::currentMSecsSinceEpoch());
        // [TODO #304, operator 2026-10-19] The edge latch guiUpdate makes
        // after ITS prepareSending call, made after this one too: without
        // it the next tick saw the same 0->1 key-up edge again and staged
        // the waveform, logged the JTTY.TXT line and called transmit() a
        // second time ~35 ms later (refused/skipped, but logged twice).
        m_iptt0 = m_iptt;
        m_btxok0 = m_btxok;
    } else {
        // This function is called recursively from stopTxMechanical()!
        // (m_auto is false by the time we call back, so it terminates.)
        stopTxMechanical();
    }
    qCDebug(mainwindow_js8) << "auto_tx_mode(" << state << ") completed.";
}

void UI_Constructor::keyPressEvent(QKeyEvent *e) {
    switch (e->key()) {
    case Qt::Key_Escape:
        qWarning() << "[TX-CAUSE] stopTx: Escape key";
        on_stopTxButton_clicked();
        stopTx();
        return;
    case Qt::Key_F5:
        on_logQSOButton_clicked();
        return;
    }

    QMainWindow::keyPressEvent(e);
}

void UI_Constructor::f11f12(int const n) {
    if (n == 11)
        setFreq(freq() - 1);
    if (n == 12)
        setFreq(freq() + 1);
}

// [#277 2026-09-27] ONE authority for "the radio is sitting on its
// TRANSMIT frequency". Both readers below used to test this themselves,
// and the second one tested something ELSE (m_transmitting) -- see
// operatingDial().
bool UI_Constructor::rigOnTxFrequency() const {
    return m_rigState.ptt() && m_rigState.split();
}

Radio::Frequency UI_Constructor::dialFrequency() {
    return Frequency{rigOnTxFrequency() ? m_rigState.tx_frequency()
                                        : m_rigState.frequency()};
}

// [#256 opdial 2026-09-18, operator] THE dial we are OPERATING on, as
// opposed to the frequency the radio happens to sit on this instant.
// While we transmit, split moves dialFrequency() to the TX frequency
// and "fake it" moves the rig's own frequency -- both are transmit
// artifacts, not a change of operating frequency, and both last only
// as long as the key is down. m_freqNominal is the operating dial: it
// is what every transmission is set from, and #249 keeps it stable
// across a keyed interval.
// Everything that holds STATE about where we are listening must read
// this and not dialFrequency(): the activity snapshot (#235) would
// otherwise clear and swap the call sign list at key-down, the Spots
// Map passband (#218) would re-judge every dot against the transmit
// frequency, decodes taken during our own transmission would be
// stamped with it and then dropped by the same-dial guard, and the
// auto-route group lookup (#237) would miss its entry.
// What deliberately still reads dialFrequency(): the dial DISPLAY and
// the API's DIAL/FREQ fields, which report what the radio is doing --
// that is the honest answer for both, and the user report behind #249
// was specifically that the display must follow the rig.
// [#277 2026-09-27, FIELD RECURRENCE on 491.3] THE TAIL IS FIXED HERE
// AFTER ALL, and the 2026-09-26 comment this replaces was wrong on its
// facts. It claimed m_freqNominal had itself absorbed the stale value so
// no test here could tell the difference. The captured recurrence
// disproves that: the nominal stayed correct the whole time, because
// #249's unkeyed branch only runs once the rig reports ptt FALSE, and by
// then the emulation has already substituted the receive frequency, so
// the nominal is never polluted in this configuration.
//
// THE ACTUAL DEFECT: this function and dialFrequency() described the
// same keyed interval with two DIFFERENT predicates, and the two
// intervals do not coincide. dialFrequency() switches to the transmit
// frequency on the RIG STATE (ptt and split). This function switched to
// the nominal on m_transmitting. m_transmitting clears when our own
// waveform ends; the rig state keeps ptt asserted until the radio has
// been told to unkey and the next poll confirms it. In between, this
// function fell through to dialFrequency(), which was still inside its
// transmit-artifact branch and handed back the transmit dial.
// Field capture 2026-09-27, emulated split, IC-7300 on 14.115:
//   19:02:32.905  stopTx, m_transmitting false
//   19:02:32.908  entry "14115000" -> "off-entry"
//                 dial=14115500 rig=14115500 nominal=14115000
//                 ptt=TRUE tx=false          <- the 3 ms is the giveaway
//   19:02:33.365  entry "off-entry" -> "14115000", ptt=false
// 460 ms of off-entry, panes and waterfall cleared and redrawn for
// nothing. Closed by asking rigOnTxFrequency() -- the same question
// dialFrequency() asks -- so the two can no longer disagree.
//
// Stages of a keyed interval, all of them: armed with frames queued and
// not yet keyed, no artifact exists and none is claimed; keyed and
// transmitting, m_transmitting; tuning, m_tune; our waveform done but
// the rig still reporting ptt with split, rigOnTxFrequency() (THIS
// fix); ptt dropped but the radio still parked on the transmit dial,
// EmulateSplitTransceiver::handle_update; emulated split with the split
// flag false, the emulation already substitutes the receive frequency
// while ptt is asserted.
//
// Cost, accepted and the same one #256 took: an operator who genuinely
// retunes inside that window has the change registered when the window
// closes rather than at the instant of the turn.
Radio::Frequency UI_Constructor::operatingDial() {
    if ((m_transmitting || m_tune || rigOnTxFrequency()) && m_freqNominal)
        return Frequency{m_freqNominal};
    return dialFrequency();
}

// [ssdetect ruling 2026-09-08; operator 2026-10-15] A speed chosen for
// transmit turns its own decoding on, and it stays on: Subspace's switch,
// and "Enable decoding of JTTY speed". ONE rule for the two routes a speed
// is chosen by -- setSubmode (buttons, API, auto-switches, restores) and
// the Mode menu's speed items, which go straight to setupJS8 (the menu
// route skipped the rule until 2026-10-15).
void UI_Constructor::speedChosenForTransmit(int submode) {
#ifdef JS8_ENABLE_FT2
    if (submode == Varicode::JS8CallFT2 && !m_l2Enabled)
        setSubspaceDecodeEnabled(true,
                                 QStringLiteral("Subspace mode entry"));
#endif
#ifdef JS8_ENABLE_JTTY
    if (submode == Varicode::JS8CallJTTY && !m_jttyDecodeShown)
        setJttyDecodeShown(true, QStringLiteral("JTTY speed chosen for transmit"));
#endif
    Q_UNUSED(submode);
}

void UI_Constructor::setSubmode(int submode) {
    // Block mode switch during active TX — stale m_TRperiod causes truncated frames
    if (m_transmitting || m_txFrameCount > 0 || !m_txFrameQueue.isEmpty()) {
        qWarning() << "[UI] setSubmode BLOCKED: submode=" << submode
                    << "m_transmitting=" << m_transmitting
                    << "m_txFrameCount=" << m_txFrameCount
                    << "queueEmpty=" << m_txFrameQueue.isEmpty();
        return;
    }
#ifdef JS8_ENABLE_JTTY
    // [JTTY, operator 2026-10-12] On a JTTY frequency the mode is
    // defined by the frequency and nowhere else: every programmatic
    // route (buttons, API, ARQ auto-match, hail trigger, restores)
    // passes here and is refused. setupJS8 covers the menu route.
    if (submode != Varicode::JS8CallJTTY && onJttyFrequency()) {
        qWarning() << "[JTTY] setSubmode REFUSED: submode=" << submode
                   << "-- the dial is a JTTY frequency";
        return;
    }
#endif
    m_nSubMode = submode;
    speedChosenForTransmit(submode);
    ui->actionModeJS8Normal->setChecked(submode == Varicode::JS8CallNormal);
    ui->actionModeJS8Fast->setChecked(submode == Varicode::JS8CallFast);
    ui->actionModeJS8Turbo->setChecked(submode == Varicode::JS8CallTurbo);
    ui->actionModeJS8Slow->setChecked(submode == Varicode::JS8CallSlow);
    ui->actionModeJS8Ultra->setChecked(submode == Varicode::JS8CallUltra);
#ifdef JS8_ENABLE_FT2
    ui->actionModeFT2->setChecked(submode == Varicode::JS8CallFT2);
#endif
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] JTTY speed has two menu items: the JTTY
    // MODE item while a JTTY frequency forces it or the operator chose
    // it, else the "JS8 (JTTY ...)" speed item.
    bool const jttyModeItem =
        submode == Varicode::JS8CallJTTY &&
        (onJttyFrequency() || ui->actionModeJTTY->isChecked());
    ui->actionModeJTTY->setChecked(jttyModeItem);
    ui->actionModeJS8JTTY->setChecked(submode == Varicode::JS8CallJTTY &&
                                      !jttyModeItem);
#endif

    // Update status-bar mode label. Submode name, with " + ARQ"
    // appended when Auto Repeat Request is active (operator-requested
    // 2026-06-06 — they want the ARQ indicator visible at the bottom
    // of the screen too, not just on the top-right modeButton). Other
    // mode-flag summaries (+MULTI, +AUTO, +HAIL, +HB+ACK) stay on the
    // modeButton — only ARQ surfaces in both places, as the visibility
    // of the reliability mode is most safety-relevant for the operator.
    updateModeStatusLabel();

    // Update mode switch buttons — block signals to prevent re-triggering
    if (ui->modeBtnNormal) { ui->modeBtnNormal->blockSignals(true); ui->modeBtnNormal->setChecked(submode == Varicode::JS8CallNormal); ui->modeBtnNormal->blockSignals(false); }
    if (ui->modeBtnFast)   { ui->modeBtnFast->blockSignals(true);   ui->modeBtnFast->setChecked(submode == Varicode::JS8CallFast);     ui->modeBtnFast->blockSignals(false); }
    if (ui->modeBtnTurbo)  { ui->modeBtnTurbo->blockSignals(true);  ui->modeBtnTurbo->setChecked(submode == Varicode::JS8CallTurbo);   ui->modeBtnTurbo->blockSignals(false); }
    if (ui->modeBtnSlow)   { ui->modeBtnSlow->blockSignals(true);   ui->modeBtnSlow->setChecked(submode == Varicode::JS8CallSlow);     ui->modeBtnSlow->blockSignals(false); }
    if (ui->modeBtnFT2)    { ui->modeBtnFT2->blockSignals(true);    ui->modeBtnFT2->setChecked(submode == Varicode::JS8CallFT2);       ui->modeBtnFT2->blockSignals(false); }
#ifdef JS8_ENABLE_JTTY
    if (ui->modeBtnJTTY)   { ui->modeBtnJTTY->blockSignals(true);   ui->modeBtnJTTY->setChecked(submode == Varicode::JS8CallJTTY);     ui->modeBtnJTTY->blockSignals(false); }
#endif

    // [ICS213] Speed change reprices the form's airtime estimate.
    if (m_ics213Dialog) m_ics213Dialog->refreshEstimate();
    if (m_ics213ReplyDialog) m_ics213ReplyDialog->refreshEstimate();

    setupJS8();
    Q_EMIT submodeChanged(Varicode::intToSubmode(submode));
}

// switchSubmode() removed — all mode switches go through setSubmode() which
// calls setupJS8() to update all layers (UI, wideGraph, dec_data.params, period
// timer). Using a "lightweight" switch caused dec_data.params mismatch leading
// to truncated TX frames after mode switch.

void UI_Constructor::updateCurrentBand() {
    QVariant state = ui->readFreq->property("state");
    if (!state.isValid()) {
        return;
    }

    auto dial_frequency = operatingDial(); // [#256]
    auto const &band_name = m_config.bands()->find(dial_frequency);

    // [TODO #235 phase 1] Two transitions are watched here: the band
    // (bandhalt, graph/map band, status) and the STANDARD ENTRY (the
    // activity snapshot). A within-band move off or onto an entry is
    // an entry transition with no band transition.
    QString const entryKey = standardEntryKey(dial_frequency);
    bool const bandChanged = m_lastBand != band_name;
    if (!bandChanged) {
        if (m_lastEntryKey != entryKey)
            applyEntryTransition(entryKey, /*bandChanged=*/false);
        return;
    }

    // [#199 bandhalt, operator 2026-08-30] A band change halts ALL
    // activity: anything left running would spend TX and journal
    // evidence against a band it no longer belongs to. Routed
    // through haltAll, the operator-Halt path (stopTxMechanical, auto-route
    // cancel, ARQ haltAll both directions, HB/CQ loop cancel,
    // visible-hail abort) plus the three things that path
    // deliberately leaves alone:
    //  - a bare API-driven attempt (autoRouteCancel returns early
    //    without the mode flag);
    //  - m_txMessageQueue (documented to SURVIVE Halt so queued
    //    relays finish -- but on a new band they'd key wrong);
    //  - pending manual-ask deadline keepers (the reply window died
    //    with the band: VOID, never journal a false failure).
    // The same-band guard above fires this exactly once per genuine
    // transition; at startup everything is idle and it is a no-op.
    // NOT stopped, deliberately: MQTT (band-independent), decoding
    // (the new band's RX), map accumulation.
    if (!m_lastBand.isEmpty()) {
        qWarning() << "[TX-CAUSE] band change halts all activity:"
                   << m_lastBand << "->" << band_name;
        haltAll(QStringLiteral("band change"));
        if (m_reach.active)
            reachStop(QStringLiteral("band changed"));
        m_txMessageQueue = {};
        m_manualAsks.clear();
        // [#261] the congestion model is keyed per entry, so a band
        // change switches lists by itself; only the shared bucket for
        // dials that are not an entry must not bleed across bands.
        m_congestionSamples.remove(QStringLiteral("off-entry"));
    }

    // [TODO #235 phase 1] the activity snapshot is keyed by standard
    // entry, one authority: the band change rides the same transition
    // (halt above, band bookkeeping below)
    applyEntryTransition(entryKey, /*bandChanged=*/true);

    m_wideGraph->setBand(band_name);
    m_spotMapWindow->setBand(band_name);

    qCDebug(mainwindow_js8) << "setting band" << band_name;

    /**
     * @brief Send WSJT-X Status message on band change
     *
     * When the band changes, send a status update to WSJT-X protocol clients
     * and native JSON API clients (if not conflicting).
     */
    // Send WSJT-X Status message if protocol is enabled (band change triggers
    // status update)
    if (m_wsjtxMessageMapper && m_config.wsjtx_protocol_enabled()) {
        QString dx_call = callsignSelected();
        QString dx_grid = "";
        if (!dx_call.isEmpty() && m_callActivity.contains(dx_call)) {
            dx_grid = m_callActivity[dx_call].grid;
        }
        QString tx_message = m_transmitting ? m_currentMessage : "";

        m_wsjtxMessageMapper->sendStatusUpdate(
            dialFrequency(), freq(),
            "JS8", // mode
            dx_call, m_config.my_callsign(), m_config.my_grid(), dx_grid,
            true, // tx_enabled
            m_transmitting,
            m_decoderBusy || m_monitoring, // decoding
            tx_message);
    }

    // Send native JSON message only if not conflicting with WSJT-X
    bool skip_json = false;
    if (m_config.wsjtx_protocol_enabled() &&
        m_config.wsjtx_server_port() == m_config.udp_server_port() &&
        m_config.wsjtx_server_name() == m_config.udp_server_name()) {
        skip_json = true;
    }

    if (!skip_json) {
        sendNetworkMessage(
            "RIG.FREQ", "",
            {{"_ID", QVariant(-1)},
             {"BAND", QVariant(band_name)},
             {"FREQ", QVariant((quint64)dialFrequency() + freq())},
             {"DIAL", QVariant((quint64)dialFrequency())},
             {"OFFSET", QVariant((quint64)freq())}});
    }
    m_lastBand = band_name;

    clearSelection();
    band_changed();
    // restore happened in applyEntryTransition (entry-keyed snapshot)
}

void UI_Constructor::displayDialFrequency() {
#if 0
    qCDebug(mainwindow_js8) << "rx nominal" << m_freqNominal;
    qCDebug(mainwindow_js8) << "tx nominal" << m_freqTxNominal;
    qCDebug(mainwindow_js8) << "offset set to" << freq() << freq();
#endif

    auto dial_frequency = dialFrequency();
    auto audio_frequency = freq();

    // [BUILD 340] Spots Map needs the dial to convert spot RF Hz to
    // audio offsets (hover display + double-click QSY).
    if (m_spotMapWindow) {
        // [#256] the map filters on where we LISTEN, not on a
        // transmit-time shift
        m_spotMapWindow->setDialFrequency(
            static_cast<qint64>(operatingDial()));
    }

    // lookup band
    auto const &band_name = m_config.bands()->find(dial_frequency);

    auto sFreq = Radio::pretty_frequency_MHz_string(dial_frequency);
    ui->currentFreq->setDigitCount(sFreq.length());
    ui->currentFreq->display(sFreq);

    // [TODO #309, operator 2026-10-19] The offset shown is where the
    // signal is ON THE AIR, transmitting or not: split's audio shift
    // (+m_XIT, e.g. 1219 -> 1719) is matched by the transmit dial moving
    // down, which the dial display above already shows (#256).
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] the mode we are in, beside the offset
    ui->labDialFreqOffset->setText(QString("%1 Hz, %2").arg(audio_frequency)
                                       .arg(jttyMode() ? "JTTY" : "JS8"));
#else
    ui->labDialFreqOffset->setText(QString("%1 Hz").arg(audio_frequency));
#endif
}

void UI_Constructor::statusChanged() { statusUpdate(); }

bool UI_Constructor::eventFilter(QObject *object, QEvent *event) {
    // [#148] Action-row buttons expand AS the window width grows.
    if (object == ui->macroHorizonalWidget &&
        event->type() == QEvent::Resize) {
        distributeActionRowWidths();
        return false;
    }
    switch (event->type()) {
    case QEvent::KeyPress:
        // [TODO #331] typing restarts the clear countdown through the
        // box's own textChanged; nothing to do here
        [[fallthrough]];
    case QEvent::MouseButtonPress:
        // reset the Tx watchdog
        resetIdleTimer();
        tx_watchdog(false);
        // [nosuppress 2026-09-29, operator ruling] A confirmation re-arm
        // used to live here, because 494.1 stopped asking after a
        // decline until the operator showed presence. That suppression
        // is gone -- the coalescing was what fixed the pile-up, and the
        // inherited behaviour is to ask every time -- so there is
        // nothing to re-arm.
        break;

    case QEvent::ChildAdded:
        // ensure our child widgets get added to our event filter
        add_child_to_event_filter(static_cast<QChildEvent *>(event)->child());
        break;

    case QEvent::ChildRemoved:
        // ensure our child widgets get d=removed from our event filter
        remove_child_from_event_filter(
            static_cast<QChildEvent *>(event)->child());
        break;

    case QEvent::MouseButtonDblClick:
        // Handled by EventFilter in UI_Constructor.cpp
        break;

    case QEvent::ToolTip:
        if (!ui->actionShow_Tooltips->isChecked()) {
            return true;
        }

        break;

    default:
        break;
    }
    return QObject::eventFilter(object, event);
}

void UI_Constructor::createStatusBar() // createStatusBar
{
    tx_status_label.setAlignment(Qt::AlignCenter);
    tx_status_label.setMinimumSize(QSize{150, 18});
    tx_status_label.setStyleSheet("QLabel{background-color: #22ff22}");
    tx_status_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    statusBar()->addWidget(&tx_status_label);

    // [TODO #332] shown only while the rig path is not answering
    rig_status_label.setAlignment(Qt::AlignCenter);
    rig_status_label.setMinimumSize(QSize{150, 18});
    rig_status_label.setStyleSheet("QLabel{background-color: #ff4444; color: white}");
    rig_status_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    rig_status_label.setToolTip(tr("Rig control answers, but too slowly or with no "
                                   "frequency. Check the rig's USB/serial link and "
                                   "flrig (or restart them), then Retry."));
    statusBar()->addWidget(&rig_status_label);
    rig_status_label.hide();

    // [TODO #335] shown only while a configured audio device is missing
    audio_status_label.setAlignment(Qt::AlignCenter);
    audio_status_label.setMinimumSize(QSize{150, 18});
    audio_status_label.setStyleSheet("QLabel{background-color: #ff4444; color: white}");
    audio_status_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    audio_status_label.setToolTip(tr("The selected audio device is not there "
                                     "(USB unplugged or re-enumerated). Both "
                                     "streams are rebuilt when it returns."));
    statusBar()->addWidget(&audio_status_label);
    audio_status_label.hide();

    config_label.setAlignment(Qt::AlignCenter);
    config_label.setMinimumSize(QSize{80, 18});
    config_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    statusBar()->addWidget(&config_label);
    config_label.hide(); // only shown for non-default configuration

    mode_label.setAlignment(Qt::AlignCenter);
    mode_label.setMinimumSize(QSize{160, 18}); // wide enough for "⚡ Subspace"
    mode_label.setStyleSheet("QLabel{background-color: #6699ff}");
    mode_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    mode_label.setText("JS8");
    statusBar()->addWidget(&mode_label);

    last_tx_label.setAlignment(Qt::AlignCenter);
    last_tx_label.setMinimumSize(QSize{150, 18});
    last_tx_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    statusBar()->addWidget(&last_tx_label);

    statusBar()->addPermanentWidget(&progressBar);
    progressBar.setMinimumSize(QSize{100, 18});
    progressBar.setFormat("%v/%m");

    statusBar()->addPermanentWidget(&wpm_label);
    wpm_label.setMinimumSize(QSize{120, 18});
    wpm_label.setFrameStyle(QFrame::Panel | QFrame::Sunken);
    wpm_label.setAlignment(Qt::AlignCenter);
}

void UI_Constructor::setup_status_bar() { last_tx_label.clear(); }

void UI_Constructor::closeEvent(QCloseEvent *e) {
        if (canSendNetworkMessage()) {
        sendNetworkMessage("STATION.CLOSING", "",
            {{"_ID", QVariant(-1)},
             {"REASON", QVariant("User closed application")}});
    }
    m_valid = false; // suppresses subprocess errors
    m_config.transceiver_offline();
    writeSettings();
    m_guiTimer.stop();
#ifdef JS8_ENABLE_FT2
    m_l2DecodeTimer.stop();
    m_l2DecodeWatcher.waitForFinished();
#ifdef JS8_ENABLE_JTTY
    m_jttyTimer.stop();
    m_jttyWatcher.waitForFinished();
#endif
#endif
    m_prefixes.reset();
    m_shortcuts.reset();
    m_mouseCmnds.reset();

    // [#255 hintquit 2026-09-18, field] A startup balloon is a Tool
    // window parented to this one. One left on screen at shutdown kept
    // the process alive on Windows, and the next start then failed on
    // the lock file. Close every one explicitly here rather than
    // relying on the parent teardown to take them with it.
    for (auto *balloon : findChildren<SpeechBalloon *>())
        balloon->close();

    Q_EMIT finished();

    QMainWindow::closeEvent(e);
}

void UI_Constructor::on_dialFreqUpButton_clicked() {
    setRig(m_freqNominal + 250);
}

void UI_Constructor::on_dialFreqDownButton_clicked() {
    setRig(m_freqNominal - 250);
}

void UI_Constructor::on_actionAdd_Log_Entry_triggered() {
    on_logQSOButton_clicked();
}

void UI_Constructor::on_actionCopyright_Notice_triggered() {
    auto const &message = tr(
        "If you make fair use of any part of this program under terms of the "
        "GNU "
        "General Public License, you must display the following copyright "
        "notice prominently in your derivative work:\n\n"
        "\"The algorithms, source code, look-and-feel of WSJT-X and related "
        "programs, and protocol specifications for the modes FSK441, FT8, JT4, "
        "JT6M, JT9, JT65, JTMS, QRA64, ISCAT, MSK144 are Copyright (C) "
        "2001-2018 by one or more of the following authors: Joseph Taylor, "
        "K1JT; Bill Somerville, G4WJS; Steven Franke, K9AN; Nico Palermo, "
        "IV3NWV; Greg Beam, KI7MT; Michael Black, W9MDB; Edson Pereira, "
        "PY2SDR; "
        "Philip Karn, KA9Q; and other members of the WSJT Development "
        "Group.\n\n"
        "Further, the source code of Subspace Edition contains material Copyright (C) "
        "2018-2019 by Jordan Sherer, KN4CRD.\"");
    JS8MessageBox::warning_message(this, message);
}

/**
 * @brief UI_Constructor::on_actionLicense_triggered
 *        Display the GPLv3 license text, compiled into the binary.
 *
 * [conveylicense] GPLv3 section 4 requires giving recipients a COPY of
 * the License along with the Program. The About dialog links
 * gnu.org, and a link is not a copy; a file beside the executable
 * does not reach a Store user either, because MSIX installs to
 * C:\Program Files\WindowsApps\<package>, which is ACL-locked.
 * Reading it from :/LICENSE is the one route that works in every
 * packaging format we ship.
 */
void UI_Constructor::on_actionLicense_triggered() {
    QFile file(QStringLiteral(":/LICENSE"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        // Never silent: a missing license resource is a compliance
        // defect, not a cosmetic one.
        qWarning() << "[LICENSE] :/LICENSE resource missing";
        JS8MessageBox::warning_message(
            this, tr("The license text could not be loaded. It is "
                     "available at https://www.gnu.org/licenses/gpl-3.0.txt"));
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Subspace Edition - License (GPLv3)"));
    dialog.resize(800, 600);

    auto *const text = new QPlainTextEdit(&dialog);
    text->setPlainText(QString::fromUtf8(file.readAll()));
    text->setReadOnly(true);
    // [conveylicense] WRAP, do not scroll sideways: the GPL half of
    // LICENSE is reflowed into paragraph-per-line form, longest line
    // 2347 chars, so NoWrap ran it off the screen and made the text
    // unreadable (operator, 2026-09-09).
    text->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    text->moveCursor(QTextCursor::Start);

    auto *const buttons =
        new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    auto *const layout = new QVBoxLayout(&dialog);
    layout->addWidget(text);
    layout->addWidget(buttons);

    dialog.exec();
}

/**
 * @brief UI_Constructor::isDecodeReady
 *        determine if decoding is ready for a given submode
 * @param submode - submode to test
 * @param k - current frame count
 * @param k0 - previous frame count
 * @param pCurrentDecodeStart - input pointer to a static integer with the
 * current decode start position
 * @param pNextDecodeStart - input pointer to a static integer with the next
 * decode start position
 * @param pStart - output pointer to the next start position when decode is
 * ready
 * @param pSz - output pointer to the next size when decode is ready
 * @param pCycle - output pointer to the next cycle when decode is ready
 * @return true if decode is ready for this submode, false otherwise
 */
bool UI_Constructor::isDecodeReady(int const submode, qint32 const k,
                                   qint32 const k0, qint32 *pCurrentDecodeStart,
                                   qint32 *pNextDecodeStart, qint32 *pStart,
                                   qint32 *pSz, qint32 *pCycle) {
    if (pCurrentDecodeStart == nullptr || pNextDecodeStart == nullptr) {
        return false;
    }

    qint32 const cycleFrames = JS8::Submode::samplesPerPeriod(submode);
    qint32 const framesNeeded = JS8::Submode::samplesNeeded(submode);
    qint32 const currentCycle = JS8::Submode::computeCycleForDecode(submode, k);
    qint32 const delta = qAbs(k - k0);

    if (delta > cycleFrames) {
        qCDebug(decoder_js8) << "-->" << JS8::Submode::name(submode)
                             << "buffer advance delta" << delta;
    }

    // say, current decode start is 360000 and the next is 540000 (right before
    // we loop) frames needed are 150000 and then we turn off rx until k is
    // 110000 and the cycle frames are 180000 and k0 is a proper 100000 we need
    // to still reset... so, if k is less than the last decode start - cycle
    // frames (in this case 360000-180000, or 180000), then we should reset.
    // but, what if k is now 182000??

    // k=182000
    // k < current (182000 < 360000) true
    // k < max(0, current-cycleframes+framesNeeded) (k < 180000+150000) true

    // k=6000
    // k < current (6000<360000) true
    // k < max(0, 360000-180000+150000) true

    // k=350000
    // k < current (350000<360000) true
    // k < max(0, 360000-350000+150000) false

    // are we in the space between the end of the last decode and the start of
    // the next decode?
    bool const deadAir =
        (k < *pCurrentDecodeStart &&
         k < qMax(0, *pCurrentDecodeStart - cycleFrames + framesNeeded));

    // on buffer loop or init, prepare proper next decode start
    if ((deadAir) || (k < k0) || (delta > cycleFrames) ||
        (*pCurrentDecodeStart == -1) || (*pNextDecodeStart == -1)) {
        *pCurrentDecodeStart = currentCycle * cycleFrames;
        *pNextDecodeStart = *pCurrentDecodeStart + cycleFrames;
    }

    bool const ready = *pCurrentDecodeStart + framesNeeded <= k;

    if (ready) {
        qCDebug(decoder_js8)
            << "-->" << JS8::Submode::name(submode) << "from"
            << *pCurrentDecodeStart << "to"
            << *pCurrentDecodeStart + framesNeeded << "k" << k << "k0" << k0;

        if (pCycle)
            *pCycle = currentCycle;
        if (pStart)
            *pStart = *pCurrentDecodeStart;
        if (pSz)
            *pSz = qMax(framesNeeded, k - (*pCurrentDecodeStart));

        *pCurrentDecodeStart = *pNextDecodeStart;
        *pNextDecodeStart = *pCurrentDecodeStart + cycleFrames;
    }

    return ready;
}

/**
 * @brief UI_Constructor::decode
 *        try decoding
 * @return true if the decoder was activated, false otherwise
 */
bool UI_Constructor::decode(qint32 k) {
    static int k0 = 9999999;
    int kZero = k0;
    k0 = k;
    qCDebug(decoder_js8)
        << "decoder checking if ready..."
        << "k" << k << "k0" << kZero << "busy?" << m_decoderBusy
        << "lock exists?"
        << (QFile{m_config.temp_dir().absoluteFilePath(".lock")}.exists());

    if (k == kZero) {
        qCDebug(decoder_js8) << "--> decoder stream has not advanced";
        return false;
    }

    if (!m_monitoring) {
        qCDebug(decoder_js8) << "--> decoder stream is not active";
        return false;
    }

    bool ready = false;

#if JS8_USE_EXPERIMENTAL_DECODE_TIMING
    ready = decodeEnqueueReady(k, kZero);
    if (ready || !m_decoderQueue.isEmpty()) {
        qCDebug(decoder_js8) << "--> decoder is ready to be run with"
                             << m_decoderQueue.count() << "decode periods";
    }
#else
    ready = decodeEnqueueReadyExperiment(k, kZero);
    if (ready || !m_decoderQueue.isEmpty()) {
        qCDebug(decoder_js8) << "--> decoder is ready to be run with"
                             << m_decoderQueue.count() << "decode periods";
    }
#endif

    //
    // TODO: what follows can likely be pulled out to an async process
    //

    // pause decoder if we are currently transmitting
    if (m_transmitting) {
        // We used to use isMessageQueuedForTransmit, and some form of checking
        // for queued messages but, that just caused problems with missing
        // decodes, so we only pause if we are actually actively transmitting.
        qCDebug(decoder_js8) << "--> decoder paused during transmit";
        return false;
    }

    if (m_decoderBusyStartTime.isValid() &&
        m_decoderBusyStartTime.msecsTo(QDateTime::currentDateTimeUtc()) <
            1000) {
        qCDebug(decoder_js8)
            << "--> decoder paused for 1000 ms after last decode start";
        return false;
    }

    int threshold =
        m_nSubMode == Varicode::JS8CallSlow ? 4000 : 2000; // two seconds
    if (isInDecodeDelayThreshold(threshold)) {
        qCDebug(decoder_js8) << "--> decoder paused for" << threshold
                             << "ms after transmit stop";
        return false;
    }

    // critical section (modifying dec_data)

    qint32 submode = -1;
    if (!decodeProcessQueue(&submode)) {
        return false;
    }

    decodeStart();

    return true;
}

/**
 * @brief UI_Constructor::decodeEnqueueReady
 *        compute the available decoder ranges that can be processed and
 *        place them in the decode queue
 * @param k - the current frame count
 * @param k0 - the previous frame count
 * @return true if decoder ranges were queued, false otherwise
 */
bool UI_Constructor::decodeEnqueueReady(qint32 k, qint32 k0) {
    // compute the next decode for each submode
    // enqueue those decodes that are "ready"
    // on an interval, issue a decode
    int decodes = 0;

    bool couldDecodeA = false;
    qint32 startA = -1;
    qint32 szA = -1;
    qint32 cycleA = -1;

    bool couldDecodeB = false;
    qint32 startB = -1;
    qint32 szB = -1;
    qint32 cycleB = -1;

    bool couldDecodeC = false;
    qint32 startC = -1;
    qint32 szC = -1;
    qint32 cycleC = -1;

    bool couldDecodeE = false;
    qint32 startE = -1;
    qint32 szE = -1;
    qint32 cycleE = -1;

#if JS8_ENABLE_JS8I
    bool couldDecodeI = false;
    qint32 startI = -1;
    qint32 szI = -1;
    qint32 cycleI = -1;
#endif

    static qint32 currentDecodeStartA = -1;
    static qint32 nextDecodeStartA = -1;
    qCDebug(decoder_js8) << "? NORMAL   " << currentDecodeStartA
                         << nextDecodeStartA;
    couldDecodeA =
        isDecodeReady(Varicode::JS8CallNormal, k, k0, &currentDecodeStartA,
                      &nextDecodeStartA, &startA, &szA, &cycleA);

    static qint32 currentDecodeStartB = -1;
    static qint32 nextDecodeStartB = -1;
    qCDebug(decoder_js8) << "? FAST     " << currentDecodeStartB
                         << nextDecodeStartB;
    couldDecodeB =
        isDecodeReady(Varicode::JS8CallFast, k, k0, &currentDecodeStartB,
                      &nextDecodeStartB, &startB, &szB, &cycleB);

    static qint32 currentDecodeStartC = -1;
    static qint32 nextDecodeStartC = -1;
    qCDebug(decoder_js8) << "? TURBO    " << currentDecodeStartC
                         << nextDecodeStartC;
    couldDecodeC =
        isDecodeReady(Varicode::JS8CallTurbo, k, k0, &currentDecodeStartC,
                      &nextDecodeStartC, &startC, &szC, &cycleC);

    static qint32 currentDecodeStartE = -1;
    static qint32 nextDecodeStartE = -1;
    qCDebug(decoder_js8) << "? SLOW     " << currentDecodeStartE
                         << nextDecodeStartE;
    couldDecodeE =
        isDecodeReady(Varicode::JS8CallSlow, k, k0, &currentDecodeStartE,
                      &nextDecodeStartE, &startE, &szE, &cycleE);

#if JS8_ENABLE_JS8I
    static qint32 currentDecodeStartI = -1;
    static qint32 nextDecodeStartI = -1;
    qCDebug(decoder_js8) << "? ULTRA    " << currentDecodeStartI
                         << nextDecodeStartI;
    couldDecodeI =
        isDecodeReady(Varicode::JS8CallUltra, k, k0, &currentDecodeStartI,
                      &nextDecodeStartI, &startI, &szI, &cycleI);
#endif

    if (couldDecodeA) {
        DecodeParams d;
        d.submode = Varicode::JS8CallNormal;
        d.start = startA;
        d.sz = szA;
        m_decoderQueue.append(d);
        decodes++;
    }

    if (couldDecodeB) {
        DecodeParams d;
        d.submode = Varicode::JS8CallFast;
        d.start = startB;
        d.sz = szB;
        m_decoderQueue.append(d);
        decodes++;
    }

    if (couldDecodeC) {
        DecodeParams d;
        d.submode = Varicode::JS8CallTurbo;
        d.start = startC;
        d.sz = szC;
        m_decoderQueue.append(d);
        decodes++;
    }

    if (couldDecodeE) {
        DecodeParams d;
        d.submode = Varicode::JS8CallSlow;
        d.start = startE;
        d.sz = szE;
        m_decoderQueue.append(d);
        decodes++;
    }

#if JS8_ENABLE_JS8I
    if (couldDecodeI) {
        DecodeParams d;
        d.submode = Varicode::JS8CallUltra;
        d.start = startI;
        d.sz = szI;
        m_decoderQueue.append(d);
        decodes++;
    }
#endif

#ifdef JS8_ENABLE_FT2
    // [noclassic 2026-09-06] Subspace enqueue removed here too (this
    // whole function is the dead JS8_USE_EXPERIMENTAL_DECODE_TIMING
    // branch, never compiled in) so NO path can ever schedule a
    // period-based Subspace decode. See the live function's note.
#endif

    return decodes > 0;
}

/**
 * @brief UI_Constructor::decodeEnqueueReadyExperiment
 *        compute the available decoder ranges that can be processed and
 *        place them in the decode queue
 *
 *        experiment with decoding on a much shorter interval than usual
 *
 * @param k - the current frame count
 * @param k0 - the previous frame count
 * @return true if decoder ranges were queued, false otherwise
 */
bool UI_Constructor::decodeEnqueueReadyExperiment(qint32 k, qint32 /*k0*/) {
    // TODO: make this non-static field of UI_Constructor?
    // map of last decode positions for each submode
    // static QMap<qint32, qint32> m_lastDecodeStartMap;

    // TODO: make this non-static field of UI_Constructor?
    // map of submodes to decode + optional alternate decode positions
    static QMap<qint32, QList<qint32>> submodes = {
        {Varicode::JS8CallSlow, {0}},
        {Varicode::JS8CallNormal, {0}},
        {Varicode::JS8CallFast, {0}},  // NORMAL: 0, 10, 20    --- ALT: 15, 25
        {Varicode::JS8CallTurbo, {0}}, // NORMAL: 0, 6, 12, 18 --- ALT: 15, 21,
                                       // 27
#if JS8_ENABLE_JS8I
        {Varicode::JS8CallUltra, {0}},
#endif
    };

    static qint32 maxSamples = JS8_RX_SAMPLE_SIZE;
    static qint32 oneSecondSamples = JS8_RX_SAMPLE_RATE;

    int decodes = 0;

    // do we have a better way to check this?
    // [TODO.md #58 build 269] Fold the sticky ARQ multi-mode latch
    // into the `multi` flag so BOTH the legacy-mode dispatcher (uses
    // `multi`) and the FT2 dispatcher below see the same effective
    // gate. Build 268 added the override at the FT2 site only; the
    // legacy-mode/alternate-positions block at line ~2071 also uses
    // this `multi` and was therefore still blind to the override.
    bool multi = ui->actionModeMultiDecoder->isChecked() ||
                 m_arqMultiModeOverride;

    // do we need to process alternate positions?
    bool skipAlt = true;

    foreach (auto submode, submodes.keys()) {
        // do we have a better way to check this?
        bool everySecond = m_wideGraph->shouldAutoSyncSubmode(submode);

        // skip if multi is disabled and this mode is not the current submode
        // and we're not autosyncing this mode
        if (!everySecond && !multi && submode != m_nSubMode) {
            continue;
        }

        // check all alternate decode positions
        foreach (auto alt, submodes.value(submode)) {
            // skip alt decode positions if needed
            if (skipAlt && alt != 0) {
                continue;
            }

            // skip alts if we are decoding every second
            if (everySecond && alt != 0) {
                continue;
            }

            qint32 const cycle = JS8::Submode::computeAltCycleForDecode(
                submode, k, alt * oneSecondSamples);
            qint32 const cycleFrames = JS8::Submode::samplesPerPeriod(submode);
            qint32 const cycleFramesNeeded =
                (submode == Varicode::JS8CallTurbo ||
                 submode == Varicode::JS8CallUltra)
                    ? JS8::Submode::samplesNeeded(submode)
                    : JS8::Submode::samplesForSymbols(submode);
            qint32 cycleFramesReady = k - (cycle * cycleFrames);
            if (cycleFramesReady < 0) {
                cycleFramesReady = k + (maxSamples - (cycle * cycleFrames));
            }

            if (!m_lastDecodeStartMap.contains(submode)) {
                m_lastDecodeStartMap[submode] = cycle * cycleFrames;
            }

            qint32 lastDecodeStart = m_lastDecodeStartMap[submode];
            qint32 incrementedBy = k - lastDecodeStart;
            if (k < lastDecodeStart) {
                incrementedBy = maxSamples - lastDecodeStart + k;
            }
            qCDebug(decoder_js8)
                << JS8::Submode::name(submode) << "alt" << alt << "cycle"
                << cycle << "cycle frames" << cycleFrames << "cycle start"
                << cycle * cycleFrames << "cycle end"
                << (cycle + 1) * cycleFrames << "k" << k << "frames ready"
                << cycleFramesReady << "incremeted by" << incrementedBy;

            if (everySecond && incrementedBy >= oneSecondSamples) {
                DecodeParams d;
                d.submode = submode;
                d.sz = cycleFrames;
                d.start = k - d.sz;
                if (d.start < 0) {
                    d.start += maxSamples;
                }
                m_decoderQueue.append(d);
                decodes++;

                // keep track of last decode position
                m_lastDecodeStartMap[submode] = k;
            } else if ((incrementedBy >= 1.5 * oneSecondSamples &&
                        cycleFramesReady >=
                            cycleFramesNeeded) || // within every 3/2 seconds
                                                  // for normal positions
                       (incrementedBy >= oneSecondSamples &&
                        cycleFramesReady >=
                            cycleFramesNeeded -
                                1.5 * oneSecondSamples) || // within the last
                                                           // 3/2 seconds of a
                                                           // new cycle
                       (incrementedBy >= oneSecondSamples &&
                        cycleFramesReady <
                            1.5 * oneSecondSamples) // within the first 3/2
                                                    // seconds of a new cycle
            ) {
                DecodeParams d;
                d.submode = submode;
                d.start = cycle * cycleFrames;
                d.sz = cycleFramesReady;
                m_decoderQueue.append(d);
                decodes++;

                // keep track of last decode position
                m_lastDecodeStartMap[submode] = k;
            }
        }
    }

#ifdef JS8_ENABLE_FT2
    // [noclassic 2026-09-06] Period-based Subspace decode pass RETIRED.
    // Audit: zero decodes from it in every diag log on disk (the async
    // scanner finds everything first), its one wired consumer (the
    // m_ft2StdSnr substitution) never fired, and its SNR-quality reason
    // is duplicated -- the scanner's engine computes SNR from the same
    // getCandidates routine (ft2_modem.cpp ~1326). Measured cost was
    // ~1.5 s CPU per 3.75 s cycle (~40% of a core, bench 2026-09-06).
    // The scanner is self-chaining (l2DecodeDone -> l2TryDecode) and
    // does not use this queue.
#endif

    return decodes > 0;
}

/**
 * @brief UI_Constructor::decodeProcessQueue
 *        process the decode queue by merging available decode ranges
 *        into the dec_data shared structure for the decoder to process
 * @param pSubmode - the lowest speed submode in this iteration
 * @return true if the decoder is ready to be run, false otherwise
 */
bool UI_Constructor::decodeProcessQueue(qint32 *pSubmode) {
    // critical section
    QMutexLocker mutex(m_detector->getMutex());

    if (m_decoderBusy) {
        int seconds =
            m_decoderBusyStartTime.secsTo(QDateTime::currentDateTimeUtc());
        if (seconds > 60) {
            qCDebug(decoder_js8) << "--> decoder should be killed!"
                                 << QString("(%1 seconds)").arg(seconds);
        } else if (seconds > 30) {
            qCDebug(decoder_js8) << "--> decoder is hanging!"
                                 << QString("(%1 seconds)").arg(seconds);
        } else {
            qCDebug(decoder_js8) << "--> decoder is busy!";
        }

        return false;
    }

    if (m_decoderQueue.isEmpty()) {
        qCDebug(decoder_js8) << "--> decoder has nothing to process!";
        return false;
    }

    int submode = -1;
    int maxDecodes = 1;

    // [TODO.md #58 build 269] Same OR-with-override as the other
    // `multi` definitions — without it the decoder dispatch picks
    // maxDecodes=1 and the FT2 enqueue gets capped out of the queue
    // when the operator is in a legacy mode with ARQ-driven multi-
    // mode active.
    bool multi = ui->actionModeMultiDecoder->isChecked() ||
                 m_arqMultiModeOverride;
    if (multi) {
        maxDecodes = JS8_ENABLE_JS8I ? 5 : 4;
    }

    int count = m_decoderQueue.count();
    if (count > maxDecodes) {
        qCDebug(decoder_js8) << "--> decoder skipping at least 1 decode cycle"
                             << "count" << count << "max" << maxDecodes;
    }

    // default to no submodes being decoded, then bitwise OR the modes together
    // to decode them all at once
    dec_data.params.nsubmodes = 0;
#ifdef JS8_ENABLE_FT2
    dec_data.params.kszFT2b = 0; // no overlap
#endif

    while (!m_decoderQueue.isEmpty()) {
        auto params = m_decoderQueue.front();
        m_decoderQueue.removeFirst();

        // skip if we are not in multi mode and the submode doesn't equal the
        // global submode
        if (!multi && params.submode != m_nSubMode) {
            continue;
        }

        if (submode == -1 || params.submode < submode) {
            submode = params.submode;
        }

        switch (params.submode) {
        case Varicode::JS8CallNormal:
            dec_data.params.kposA = params.start;
            dec_data.params.kszA = params.sz;
            dec_data.params.nsubmodes |= (params.submode + 1);
            break;
        case Varicode::JS8CallFast:
            dec_data.params.kposB = params.start;
            dec_data.params.kszB = params.sz;
            dec_data.params.nsubmodes |= (params.submode << 1);
            break;
        case Varicode::JS8CallTurbo:
            dec_data.params.kposC = params.start;
            dec_data.params.kszC = params.sz;
            dec_data.params.nsubmodes |= (params.submode << 1);
            break;
        case Varicode::JS8CallSlow:
            dec_data.params.kposE = params.start;
            dec_data.params.kszE = params.sz;
            dec_data.params.nsubmodes |= (params.submode << 1);
            break;
#if JS8_ENABLE_JS8I
        case Varicode::JS8CallUltra:
            dec_data.params.kposI = params.start;
            dec_data.params.kszI = params.sz;
            dec_data.params.nsubmodes |= (params.submode << 1);
            break;
#endif
#ifdef JS8_ENABLE_FT2
        // [noclassic 2026-09-06] JS8CallFT2 case removed -- nothing
        // enqueues Subspace segments any more, so bit 4 (16) is never
        // set and the period-based Subspace decoder never runs.
#endif
        }
    }

    if (submode == -1) {
        qCDebug(decoder_js8) << "--> decoder has no segments to decode!";
        return false;
    }

    dec_data.params.syncStats = (m_wideGraph->shouldDisplayDecodeAttempts() ||
                                 m_wideGraph->isAutoSyncEnabled());
    dec_data.params.newdat = 1;

    auto const period_unsigned = JS8::Submode::period(submode);
    // Need to use a signed integer here,
    auto const period_signed = (int)period_unsigned;
    // as (2 - period_unsigned) results in an enourmeous number close to 2**32.
    auto const t =
        DriftingDateTime::currentDateTimeUtc().addSecs(2 - period_signed);
    auto const ihr = t.toString("hh").toInt();
    auto const imin = t.toString("mm").toInt();
    auto const isec = t.toString("ss").toInt();

    dec_data.params.nutc = code_time(ihr, imin, isec - isec % period_unsigned);
    dec_data.params.nfqso = freq();
    dec_data.params.nfa =
        m_wideGraph->filterEnabled() ? m_wideGraph->filterMinimum() : 0;
    dec_data.params.nfb =
        m_wideGraph->filterEnabled() ? m_wideGraph->filterMaximum() : 5000;

    // [alldate 2026-09-06] Date-rollover check moved into writeAllTxt
    // itself (it owns the header) -- this site stopped running in
    // Subspace-only sessions when noclassic idled the period pass.

    // keep track of the minimum submode
    if (pSubmode)
        *pSubmode = submode;

    return true;
}

/**
 * @brief UI_Constructor::decodeStart
 *        copy the dec_data structure to shared memory and
 *        remove the lock file to start the decoding process
 */
void UI_Constructor::decodeStart() {
    // critical section
    QMutexLocker mutex(m_detector->getMutex());

    if (m_decoderBusy) {
        qCDebug(decoder_js8) << "--> decoder cannot start...busy (busy flag)";
        return;
    }

#ifdef JS8_ENABLE_FT2
    // Standard FT2 decoder is disabled when L2 is active (nsubmodes bit 4
    // not set), so no Fortran state overlap — no need to defer.
#endif

    // Mark the decoder busy; decodeDone is responsible for marking
    // the decode _not_ busy

    decodeBusy(true);
    qCDebug(decoder_js8) << "--> decoder starting"
                         << " --> kin:" << dec_data.params.kin
                         << " --> newdat:" << dec_data.params.newdat
                         << " --> nsubmodes:" << dec_data.params.nsubmodes
                         << " --> A:" << dec_data.params.kposA
                         << dec_data.params.kposA + dec_data.params.kszA
                         << QString("(%1)").arg(dec_data.params.kszA)
                         << " --> B:" << dec_data.params.kposB
                         << dec_data.params.kposB + dec_data.params.kszB
                         << QString("(%1)").arg(dec_data.params.kszB)
                         << " --> C:" << dec_data.params.kposC
                         << dec_data.params.kposC + dec_data.params.kszC
                         << QString("(%1)").arg(dec_data.params.kszC)
                         << " --> E:" << dec_data.params.kposE
                         << dec_data.params.kposE + dec_data.params.kszE
                         << QString("(%1)").arg(dec_data.params.kszE)
                         << " --> I:" << dec_data.params.kposI
                         << dec_data.params.kposI + dec_data.params.kszI
                         << QString("(%1)").arg(dec_data.params.kszI);

    m_decoder.decode();
}

/**
 * @brief UI_Constructor::decodeBusy
 *        mark the decoder as currently busy (to prevent overlapping decodes)
 * @param b - true if busy, false otherwise
 */
void UI_Constructor::decodeBusy(bool b) // decodeBusy()
{
    m_decoderBusy = b;

    if (m_decoderBusy) {
        updateTxStatusLabel();

        m_decoderBusyStartTime = QDateTime::
            currentDateTimeUtc(); // DriftingDateTime::currentDateTimeUtc();
        m_decoderBusyFreq = operatingDial(); // [#256]
        m_decoderBusyBand = m_config.bands()->find(m_decoderBusyFreq);
    }
}

/**
 * @brief UI_Constructor::decodeDone
 *        clean up after a decode is finished
 */
void UI_Constructor::decodeDone() {
    // critical section
    QMutexLocker mutex(m_detector->getMutex());

    dec_data.params.newdat = false;
    m_RxLog = 0;

    // cleanup old cached messages (messages > submode period old)

    // [POS-DEDUP 2026-07-14] Entry value is now FrameCacheEntry
    // (recent occurrences). Evict on the NEWEST occurrence's age.
    // Safe floor: the L2 ring holds 7.5 s, so an entry older than
    // one period (>= 15 s via the mode-agnostic key 0) can no longer
    // be re-decoded from the ring and carries no dedup value.
    // [PLACEKEY 2026-09-30] age by the newest occurrence across every
    // place; an entry with no places is empty.
    std::erase_if(m_messageDupeCache, [](auto const &it) {
        auto const newest = it.second.newest();
        return !newest.isValid() ||
               newest.secsTo(QDateTime::currentDateTimeUtc()) >
                   JS8::Submode::period(it.first.submode);
    });
    // [ONESENDER] two periods after the true place's last frame (CopyPlace).
    std::erase_if(m_copyPlaces, [](auto const &c) {
        return c.when.secsTo(QDateTime::currentDateTimeUtc()) >
               2 * static_cast<qint64>(JS8::Submode::period(c.submode));
    });

    decodeBusy(false);
}

QDateTime UI_Constructor::nextTransmitCycle() {
    auto timestamp = DriftingDateTime::currentDateTimeUtc();

    // remove milliseconds
    auto t = timestamp.time();
    t.setHMS(t.hour(), t.minute(), t.second());
    timestamp.setTime(t);

    // round to 15 second increment
    int secondsSinceEpoch = (timestamp.toMSecsSinceEpoch() / 1000);
    int delta = roundUp(secondsSinceEpoch, m_TRperiod) + 1 - secondsSinceEpoch;
    timestamp = timestamp.addSecs(delta);

    return timestamp;
}

void processDecodeEvent(); // JS8_Mainwindow/processDecodeEvent.cpp

bool UI_Constructor::hasExistingMessageBufferToMe(int *const pOffset) {
    for (auto const [offset, buffer] : m_messageBuffer.asKeyValueRange()) {
        // if this is a valid buffer and it's to me...
        if (buffer.cmd.utcTimestamp.isValid() &&
            buffer.cmd.to == m_config.my_callsign()) {
            if (pOffset)
                *pOffset = offset;
            return true;
        }
    }

    return false;
}

bool UI_Constructor::hasExistingMessageBuffer(int submode, int offset,
                                              bool drift, int *pPrevOffset) {
    if (m_messageBuffer.contains(offset)) {
        if (pPrevOffset)
            *pPrevOffset = offset;
        return true;
    }

    int const range = JS8::Submode::rxThreshold(submode);

    QList<int> offsets = generateOffsets(offset - range, offset + range);

    foreach (int prevOffset, offsets) {
        if (!m_messageBuffer.contains(prevOffset)) {
            continue;
        }

        if (drift) {
            m_messageBuffer[offset] = m_messageBuffer[prevOffset];
            m_messageBuffer.remove(prevOffset);
        }

        if (pPrevOffset)
            *pPrevOffset = prevOffset;
        return true;
    }

    return false;
}

// [EARLY-FRAMES 2026-07-22] Hold a data frame that arrived before the
// header frame which will open its message buffer. Bounded two ways so
// stray traffic (other stations' body frames whose header we never
// decode) cannot accumulate: drop anything older than the age limit,
// then cap the total, oldest out first.
namespace {
constexpr int EARLY_FRAME_MAX_AGE_S = 60;   // header should land within
                                            // a few passes; 60 s covers a
                                            // long message plus late decode
constexpr int EARLY_FRAME_CAP       = 32;   // ~3 full messages' worth
}

void UI_Constructor::holdEarlyTextFrame(ActivityDetail const &d) {
    auto const now = DriftingDateTime::currentDateTimeUtc();
    for (int i = m_earlyTextFrames.size() - 1; i >= 0; --i) {
        if (m_earlyTextFrames.at(i).utcTimestamp.secsTo(now) >
            EARLY_FRAME_MAX_AGE_S) {
            m_earlyTextFrames.removeAt(i);
        }
    }
    m_earlyTextFrames.append(d);
    while (m_earlyTextFrames.size() > EARLY_FRAME_CAP) {
        m_earlyTextFrames.removeFirst();
    }
    qCDebug(mainwindow_js8)
        << "[EARLY-FRAMES] held frame with no buffer yet: offset=" << d.offset
        << "absPos=" << d.absPos << "held=" << m_earlyTextFrames.size();
}

// Move held frames belonging to the message just opened at `offset` into
// its buffer. "Belonging" is decided by the monotonic ring position, not
// by arrival order: the header is always transmitted FIRST, so a frame of
// this message sits LATER on the ring than the header. Anything at or
// before the header's position is from an earlier message and is dropped.
// Frames are appended in whatever order they come out — the assembly step
// already sorts by ring position, which is the whole point.
void UI_Constructor::drainEarlyTextFrames(int submode, int offset,
                                          std::int64_t headerAbsPos) {
    if (m_earlyTextFrames.isEmpty() || headerAbsPos <= 0) {
        return;
    }
    int const range = JS8::Submode::rxThreshold(submode);
    int moved = 0;
    for (int i = m_earlyTextFrames.size() - 1; i >= 0; --i) {
        auto const &e = m_earlyTextFrames.at(i);
        if (e.submode != submode || qAbs(e.offset - offset) > range) {
            continue;
        }
        if (e.absPos > headerAbsPos) {
            m_messageBuffer[offset].msgs.append(e);
            ++moved;
        }
        m_earlyTextFrames.removeAt(i);   // consumed or stale — either way
    }
    if (moved) {
        qCWarning(mainwindow_js8)
            << "[EARLY-FRAMES] restored" << moved
            << "frame(s) decoded before their header into buffer at offset="
            << offset << "headerAbsPos=" << headerAbsPos;
    }
}

// [TODO #112 2026-07-23] THE speed-change gate — one definition, used by
// the UI polls AND the TCP API (MODE.SET_SPEED). It previously existed
// only as two inline copies inside guiUpdate that had already drifted
// (one omitted the !m_tune term), and the API had no copy at all, so a
// client could force a speed change while every button was greyed out.
// V3 native frames exist only in the Subspace transport, so a mid-session
// switch kills the transfer — hence hasActiveRxWindow() (V3-specific);
// V2 text keeps its mid-session speed freedom by design.
// [txidle 2026-08-30] The radio-idle fact ALONE: nothing sending,
// nothing queued, no transfer under way in either direction. The
// executor's own speed pin/restore ask THIS question -- asking the
// operator-lock version below locked the mode out of its own start
// (KQ4ODY: any start from Fast/Turbo refused "tx busy", because
// autoRouteBegin had already raised the mode flag).
bool UI_Constructor::txIdleNow() const {
    // [arqgap 2026-08-30] Either direction: an active TX session
    // owns the radio through its between-chunk gaps too.
    bool const arqBusy =
        m_chunkedArq && (m_chunkedArq->hasActiveTxSession() ||
                         m_chunkedArq->hasActiveRxWindow());
    // [armedgate 2026-08-30] Send PRESSED but the slot not yet keyed
    // is busy too: none of the other terms are true in that window,
    // so an auto-route started there ran concurrently with the
    // operator's message and adopted ITS end as the probe's TX-END
    // (field: K4EXA attempt, TX-END 8.4 s after SEND -- impossible
    // for a Normal frame). The button stays checked from the press
    // until resetMessage() unchecks it after the completed burst.
    return !m_transmitting && !m_tune && m_txFrameCount == 0 &&
           m_txFrameQueue.isEmpty() && !m_nativeBinaryTxActive &&
           !arqBusy && !ui->startTxButton->isChecked();
}

// [operator 2026-08-30] ONE wording authority for "the radio is
// busy, wait": empty when idle, otherwise the toast text. Shared by
// auto-route Start and the relay-builder Done so the two can never
// say different things for the same state.
QString UI_Constructor::txBusyToastText() const {
    // [arqgap 2026-08-30] hasActiveTxSession covers the quiet gaps
    // BETWEEN chunks of an outgoing ARQ transfer, where nothing is
    // keyed and the queues are empty but the session owns the radio.
    if (m_nativeBinaryTxActive ||
        (m_chunkedArq && (m_chunkedArq->hasActiveTxSession() ||
                          m_chunkedArq->hasActiveRxWindow())))
        return tr("Transfer already in progress");
    if (!txIdleNow())
        return tr("Wait until outgoing message completed");
    return {};
}

// [speedsplit] "May the operator change speed?" -- the Build-362
// terms exactly (blocks only what a speed change would corrupt in
// flight: keyed TX, tune, frames pending, queue, binary send, ARQ
// RECEIVE window) plus the auto-route mode lock (2026-08-28: the
// executor pins the speed for the whole mode). Deliberately ALLOWS
// the ARQ send session's between-chunk waits and the Send-armed
// pre-key seconds, as every build through last night did.
// [#261 2026-09-20, operator design; replaces the 2026-08-31 duty
// cycle, which read "someone transmitted in 60% of the last 5 minutes"
// when the operator's own relay exchange came back at him]
QString UI_Constructor::congestionKey() const {
    return m_lastEntryKey.isEmpty() ? QStringLiteral("off-entry")
                                    : m_lastEntryKey;
}

void UI_Constructor::recordCongestionFrame(int offset, int bits) {
    if (offset <= 0)
        return;
    qint64 const now = QDateTime::currentSecsSinceEpoch();
    auto &list = m_congestionSamples[congestionKey()];
    // [operator 2026-09-20] the RANGE takes one vote per message (First
    // frames); OCCUPANCY takes every frame, so a long message holds its
    // position until 3 min after its LAST frame and a lost First frame
    // still occupies.
    list.append({offset, now,
                 (bits & Varicode::JS8CallFirst) == Varicode::JS8CallFirst});
    while (!list.isEmpty() && list.first().secs < now - kCongestionRangeSecs)
        list.removeFirst();
}

int UI_Constructor::bandCongestionIndex() const {
    QString const key = congestionKey();
    qint64 const now = QDateTime::currentSecsSinceEpoch();
    auto &list = m_congestionSamples[key];
    while (!list.isEmpty() && list.first().secs < now - kCongestionRangeSecs)
        list.removeFirst();

    // 1. the usual range, re-derived on every call so it follows the
    //    traffic up and down [operator 2026-09-20: "keep adjusting the
    //    size of the available passband continuously"]: the central
    //    95% of the MESSAGES (First frames) heard on this entry in the
    //    last hour; the full passband above the HB sub-band until
    //    kCongestionMinSamples messages are in hand; a range learned
    //    earlier on this entry (this session or persisted) stands in
    //    until then.
    int lo = kCongestionLo;
    int hi = kCongestionHi;
    QString basis = QStringLiteral("full");
    // [operator 2026-09-20: "I specified over 1000 Hz"] messages in the
    // HB sub-band do not vote on the range at all; 75 of 98 messages
    // on 14.078 were heartbeats below 1000 and they had pulled the
    // 97.5th percentile down to 1588.
    QList<int> offs;
    for (auto const &s : list)
        if (s.first && s.offset >= kCongestionLo)
            offs.append(s.offset);
    bool const onEntry = key != QStringLiteral("off-entry");
    bool const magnetDial =
        onEntry && entryGroup(key.toLongLong())
                           .compare(QStringLiteral("@MAGNET"),
                                    Qt::CaseInsensitive) == 0;
    bool const standardDial =
        onEntry && FrequencyList_v3::is_default_frequency(key.toLongLong());
    // Known policies first, the explicit one (a group the operator
    // set on the entry) before the implicit one (JS8's default table);
    // the learned window is the fallback for everything else.
    if (magnetDial) {
        lo = kCongestionMagnetLo;
        hi = kCongestionMagnetHi;
        basis = QStringLiteral("@MAGNET");
    } else if (standardDial) {
        // [operator 2026-09-20] a JS8 default frequency uses JS8's own
        // recommended window, the green bar on the waterfall scale:
        // 1000-2500, no calculation, nothing learned or persisted.
        lo = kCongestionStdLo;
        hi = kCongestionStdHi;
        basis = QStringLiteral("standard");
    } else if (offs.size() >= kCongestionMinSamples) {
        std::sort(offs.begin(), offs.end());
        int const n = offs.size();
        int const pLo = offs.at(n * 25 / 1000);
        int const pHi = offs.at(qMin(n - 1, n * 975 / 1000));
        lo = qBound(kCongestionLo, pLo, kCongestionHi - kCongestionSlotHz);
        hi = qBound(lo + kCongestionSlotHz, pHi, kCongestionHi);
        m_congestionRange[key] = {lo, hi, n};
        basis = QStringLiteral("learned");
    } else if (auto const r = m_congestionRange.constFind(key);
               r != m_congestionRange.cend()) {
        lo = r->lo;
        hi = r->hi;
        basis = QStringLiteral("remembered");
    }

    // 2. a 70 Hz grid over the range; every offset heard in the last
    //    3 minutes occupies its position.
    int const positions = qMax(1, (hi - lo) / kCongestionSlotHz);
    QSet<int> occupied;
    for (auto const &s : list) {
        if (s.secs < now - kCongestionOccSecs)
            continue;
        if (s.offset < lo || s.offset > hi)
            continue;
        occupied.insert(qMin(positions - 1, (s.offset - lo) / kCongestionSlotHz));
    }

    // 3. 1 = every position free, 10 = every position taken.
    int const idx = qBound(
        1, 1 + qRound(9.0 * occupied.size() / positions), 10);
    if (idx != m_congestionLastIndex) {
        qWarning() << "[CONGEST]" << key << "range" << lo << "-" << hi
                   << basis << "msgs=" << offs.size()
                   << "frames=" << list.size() << "occupied="
                   << occupied.size() << "/" << positions << "->" << idx;
        m_congestionLastIndex = idx;
    }
    return idx;
}

// [#207 waitopts] Map Options dialog pushes changes here; persisted
// immediately so a crash never loses the operator's choice.
void UI_Constructor::setReachWaitConfig(int mode, int threshOnAir,
                                        int threshPskr) {
    m_reachWaitMode = qBound(0, mode, 3);
    m_reachBusyThreshold = qBound(1, threshOnAir, 10);
    m_reachBusyThresholdPskr = qBound(1, threshPskr, 10);
    // Timestamp every change: a mid-run mode switch changes the
    // wait math, and the 2026-09-01 21:00 run was unattributable
    // without this.
    qCWarning(mainwindow_js8)
        << "[REACH] wait config: mode" << m_reachWaitMode
        << "(0 short/1 on-air/2 long/3 pskr) thresholds"
        << m_reachBusyThreshold << "/" << m_reachBusyThresholdPskr;
    m_settings->beginGroup("UI_Constructor");
    m_settings->setValue("ReachWaitMode", m_reachWaitMode);
    m_settings->setValue("ReachBusyThreshold", m_reachBusyThreshold);
    m_settings->setValue("ReachBusyThresholdPskr",
                         m_reachBusyThresholdPskr);
    m_settings->endGroup();
}

// [stamon, TODO #210] Debug follow window: one per station,
// reachable only through the env-gated right-click entry.
void UI_Constructor::openStationMonitor(QString const &call) {
    if (auto w = m_stationMonitors.value(call)) {
        w->show();
        w->raise();
        w->activateWindow();
        return;
    }
    auto *w = new StationMonitorWindow(
        m_settings, call,
        m_config.writeable_data_dir().absoluteFilePath(
            QStringLiteral("DIRECTED.TXT")),
        m_config.writeable_data_dir().absoluteFilePath(
            QStringLiteral("ALL.TXT")),
        m_config.my_callsign());
    w->setShowHbProbe([this]() {
        return ui->actionShow_Band_Heartbeats_and_ACKs->isChecked();
    });
    // [monlinks, operator 2026-09-03] Callsigns in monitor lines
    // act as buttons: single click = select that call (the ONE
    // selectCallsign path, same as the API); double click = select
    // AND QSY to its last-heard offset, >1000 Hz rule (the
    // waterfall's click-to-call floor).
    connect(w, &StationMonitorWindow::callClicked, this,
            [this](QString const &c) { selectCallsign(c); });
    // [TODO #214] Right-click "Open station monitor" on a linked
    // call — create-or-raise, same path as every other entry.
    connect(w, &StationMonitorWindow::openMonitorRequested, this,
            &UI_Constructor::openStationMonitor);
    connect(w, &StationMonitorWindow::callDoubleClicked, this,
            [this](QString const &c) {
                selectCallsign(c);
                // [audit L8] the list SHOWN (JTTY stations in JTTY mode)
                auto const &shown = shownCallActivity();
                if (auto const it = shown.constFind(c.toUpper());
                    it != shown.constEnd() &&
                    qsyOffsetAllowed(it->offset))
                    changeFreq(it->offset);
            });
    w->setAttribute(Qt::WA_DeleteOnClose);
    m_stationMonitors.insert(call, w);
    // [operator 2026-10-13, ruling] JTTY mode backfills from JTTY.TXT
    // ONLY; JS8 mode from DIRECTED.TXT + ALL.TXT as before.
#ifdef JS8_ENABLE_JTTY
    if (jttyMode())
        jttyBackfillMonitor(w);
    else
#endif
    w->runBackfill(); // after the probes: backfill obeys HB filter
    w->show();
}

// [stamon] Shared entry for the spots-map right-click: a one-item
// menu. Standard feature since Build 465.
void UI_Constructor::stationMonitorMenu(QString const &call,
                                        QPoint const &globalPos) {
    if (call.isEmpty() || call.startsWith(QLatin1Char('@')) || jttyMode())
        return; // [JTTY] no monitors in JTTY mode
    auto *menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    connect(menu->addAction(
                tr("Open station monitor for %1").arg(call)),
            &QAction::triggered, this,
            [this, call]() { openStationMonitor(call); });
    menu->popup(globalPos);
}

void UI_Constructor::feedStationMonitors(
    QString const &from, QString const &to, QString const &relayPath,
    QString const &text, int offset, QDateTime const &utc,
    int submode) {
    for (auto it = m_stationMonitors.begin();
         it != m_stationMonitors.end();)
        if (it.value().isNull()) {
            it = m_stationMonitors.erase(it); // closed (DeleteOnClose)
        } else {
            it.value()->feed(from, to, relayPath, text, offset, utc,
                             submode);
            ++it;
        }
}

bool UI_Constructor::canChangeSpeedNow() const {
    bool const arqRxBusy =
        m_chunkedArq && m_chunkedArq->hasActiveRxWindow();
    return !m_transmitting && !m_tune && m_txFrameCount == 0 &&
           m_txFrameQueue.isEmpty() && !m_nativeBinaryTxActive &&
           !arqRxBusy && !m_autoRouteActive;
}

bool UI_Constructor::hasClosedExistingMessageBuffer(int offset) {
#if 0
    int range = 10;
    if(m_nSubMode == Varicode::JS8CallFast){ range = 16; }
    if(m_nSubMode == Varicode::JS8CallTurbo){ range = 32; }

    return offset - range <= m_lastClosedMessageBufferOffset && m_lastClosedMessageBufferOffset <= offset + range;
#elif 0
    int range = 10;
    if (m_nSubMode == Varicode::JS8CallFast) {
        range = 16;
    }
    if (m_nSubMode == Varicode::JS8CallTurbo) {
        range = 32;
    }

    return m_lastClosedMessageBufferOffset - range <= offset &&
           offset <= m_lastClosedMessageBufferOffset + range;
#else
    Q_UNUSED(offset);
#endif
    return false;
}

void UI_Constructor::logCallActivity(CallDetail d, bool spot) {
    // don't log empty calls
    if (d.call.trimmed().isEmpty()) {
        return;
    }

    // don't log relay calls
    if (d.call.contains(">")) {
        return;
    }

    // [TODO #235 phase 1, rule 9] The call list describes THIS dial.
    // A decode stamped with another dial (a decoder cycle that began
    // before a retune) must not land in the freshly cleared list; its
    // SNR and offset were measured somewhere else. One choke point for
    // every producer (decodes, commands, spots).
    if (!decodeDialIsCurrent(d.dial)) {
        qCDebug(mainwindow_js8) << "[ENTRY] call" << d.call
                                << "dropped: decode dial" << d.dial
                                << "!= dial" << dialFrequency();
        return;
    }

    // [TODO.md #66 build 275] Don't log MYCALL as a remote station.
    // Single-point fix at the choke point — at least 7 upstream sites
    // (processDecodeEvent / processCommandActivity / processRxActivity)
    // pass `cd.call = attribFrom` straight through, so trapping it
    // here covers every path: audio loopback / RX-during-TX, TCP API
    // echo, third-party relay carrying our call, recall/replay.
    //
    // General rule (operator preference, 2026-06-15): compare on the
    // FULL callsign, not base. WM8Q operating from home filters out
    // "WM8Q" only; "WM8Q/P" (the operator's portable rig, same person
    // legally) is a separate logical station and SHOULD appear in
    // Call Activity so the operator can see their own field
    // operations from a stationary console.
    QString const myCall = m_config.my_callsign().trimmed();
    if (!myCall.isEmpty() &&
        d.call.compare(myCall, Qt::CaseInsensitive) == 0) {
        return;
    }

    if (m_callActivity.contains(d.call)) {
        // update (keep grid)
        CallDetail old = m_callActivity[d.call];
        if (d.grid.isEmpty() && !old.grid.isEmpty()) {
            d.grid = old.grid;
        }
        // [#244 2026-09-15, log-proven] A relay-learned entry (snr -64,
        // "through" set: every callsign in a terminal relay's path,
        // the relay station included) carries no reading. It may ADD
        // a station we never heard; it must never degrade one we did:
        // keep the measured SNR, the offset it was measured at, and
        // the direct (empty) "through". Field: W8UFO heard at -1 dB,
        // re-logged -64 one second later when its relay assembled,
        // and "QUERY CALL W8UFO?" was answered "YES (8M)" with no SNR.
        // Same omission in stock 2.2.0 ("update (keep grid)" kept only
        // the grid).
        if (d.snr <= -64 && !d.through.isEmpty() && old.snr > -64) {
            d.snr = old.snr;
            d.offset = old.offset;
            d.through = old.through;
            // the reading and the time it was taken belong together:
            // "YES +05 (3m)" must describe the same decode
            d.utcTimestamp = old.utcTimestamp;
        }
        if (!d.ackTimestamp.isValid() && old.ackTimestamp.isValid()) {
            d.ackTimestamp = old.ackTimestamp;
        }
        if (!d.cqTimestamp.isValid() && old.cqTimestamp.isValid()) {
            d.cqTimestamp = old.cqTimestamp;
        }
        // Sub-band-aware offset preservation: a frame in the HB/hailing
        // sub-band (below 1000 Hz) is presence-only traffic, not QSO content.
        // If the stored offset is outside the sub-band, keep it as the
        // last-known QSO operating frequency rather than overwriting with
        // the sub-band number. Non-sub-band updates always win; same-sub-
        // band updates replace normally.
        // [operator 2026-10-22, "change the criterion to simply <1000"] The
        // sub-band was 500-1000: an HB reply at 498 Hz counted as a QSO
        // offset and froze the call list there while the station's later
        // frames at 500-1000 were all refused (band activity showed them).
        constexpr int subbandHigh = 1000;
        bool newInSub = d.offset < subbandHigh;
        bool oldOutOfSub = old.offset >= subbandHigh;
        if (newInSub && oldOutOfSub) {
            d.offset = old.offset;
        }
        m_callActivity[d.call] = d;
    } else {
        // create
        m_callActivity[d.call] = d;

        // notification of old and new callsigns
        if (m_logBook.hasWorkedBefore(d.call, "")) {
            tryNotify("call_old", d.submode);
        } else {
            tryNotify("call_new", d.submode);
        }
    }

    // enqueue for spotting to psk reporter
    if (spot) {
        m_rxCallQueue.append(d);
    }

    // [myears2 2026-08-15] Universal Spots-Map coverage at THE choke
    // point every decode path funnels through: any station we decode
    // DIRECTLY (not relay-learned: through empty, real SNR) gets a
    // presence entry and a ME -> station heard-edge on the All map.
    // The command-level feed still adds sanctioned message-borne
    // grids; this catches every other decode (field: WD5EED,
    // KF0FSV/P heard with no line from us).
    if (m_spotMapWindow && spot && d.through.isEmpty() && d.snr > -64) {
        QString const myC = m_config.my_callsign().trimmed();
        if (!myC.isEmpty() &&
            d.call.compare(myC, Qt::CaseInsensitive) != 0) {
            QString const band = m_config.bands()->find(
                static_cast<Radio::Frequency>(d.dial));
            // [passband #218] d.dial + d.offset IS this station's
            // transmit frequency, measured by us, first-hand. It was
            // already being computed here (d.dial picks the band two
            // lines up) and then discarded. Recording it is what lets
            // the passband filter judge on our own evidence instead of
            // on PSKR reports from other people's receivers.
            m_spotMapWindow->addHearingReport(
                band, d.call, m_callActivity.value(d.call).grid, {}, {},
                /*reportedToMeSnr=*/-99, QDateTime{}, /*heardSnr=*/-99,
                /*source=*/QString{},
                /*hearerRfHz=*/d.dial + d.offset);
            // [#168] Carry the SNR WE measured. It was being dropped,
            // so every "we hear X" edge stored -99 -- the map knew who
            // we could hear but never how well, which is exactly the
            // hop-1 question relay selection asks (2026-08-21).
            //
            // [passband #218] NO frequency here: the hearer on this
            // call is US. d.dial + d.offset is THEIR transmit
            // frequency, not ours, and this record is about our own
            // station.
            // [linehz] The line ME -> them was observed at THEIR
            // transmit frequency, d.dial + d.offset.
            m_spotMapWindow->addHearingReport(
                band, myC, m_config.my_grid(), {d.call}, {QString()},
                /*reportedToMeSnr=*/-99, QDateTime{},
                /*heardSnr=*/d.snr, /*source=*/QString{},
                /*hearerRfHz=*/0, /*edgeHz=*/d.dial + d.offset);
        }
    }

    // Mark the call-list model dirty so the next once-per-second tick
    // does a full rebuild. Cheap — plain int increment; wrapping is
    // harmless since we only compare for equality against the last
    // rendered version.
    ++m_callActivityVersion;
}

// [#167 2026-08-21] `thirdPartyIsEvidence` says whether this frame
// proves FROM received TO. The us->from edge below is never in doubt --
// we decoded it ourselves -- but the third-party edge is only real for
// a reply or directed free text (Varicode::isCommandReceptionEvidence).
// This graph feeds the call-detail popup's "HEARING:" line, which was
// listing every station a call had merely PROBED, the same defect the
// Spots Map had; both now read the one authority rather than each
// deciding locally.
void UI_Constructor::logHeardGraph(QString from, QString to,
                                   bool thirdPartyIsEvidence) {
    auto my_callsign = m_config.my_callsign();

    // hearing
    if (m_heardGraphOutgoing.contains(my_callsign)) {
        m_heardGraphOutgoing[my_callsign].insert(from);
    } else {
        m_heardGraphOutgoing[my_callsign].insert(from);
    }

    // heard by
    if (m_heardGraphIncoming.contains(from)) {
        m_heardGraphIncoming[from].insert(my_callsign);
    } else {
        m_heardGraphIncoming[from] = {my_callsign};
    }

    // [#167] Group traffic was already excluded for @ALLCALL only, so
    // a frame to @SUBSPACE (or any other group) drew an edge to the
    // GROUP NAME as if it were a station. Any '@' target is a
    // broadcast and proves nothing about a specific station.
    if (to.isEmpty() || to.startsWith(QLatin1Char('@')) ||
        !thirdPartyIsEvidence) {
        return;
    }

    // hearing
    if (m_heardGraphOutgoing.contains(from)) {
        m_heardGraphOutgoing[from].insert(to);
    } else {
        m_heardGraphOutgoing[from] = {to};
    }

    // heard by
    if (m_heardGraphIncoming.contains(to)) {
        m_heardGraphIncoming[to].insert(from);
    } else {
        m_heardGraphIncoming[to] = {from};
    }
}

QString UI_Constructor::lookupCallInCompoundCache(QString const &call) {
    QString myBaseCall = Radio::base_callsign(m_config.my_callsign());
    if (call == myBaseCall) {
        return m_config.my_callsign();
    }
    return m_compoundCallCache.value(call, call);
}

void UI_Constructor::spotReport(int const submode, int const dial,
                                int const offset, int const snr,
                                QString const &callsign, QString const &grid) {
    if (!m_config.spot_to_reporting_networks() ||
        (m_config.spot_blacklist().contains(callsign) ||
         m_config.spot_blacklist().contains(Radio::base_callsign(callsign))))
        return;

    Q_EMIT spotClientEnqueueSpot(callsign, grid, submode, dial, offset, snr);
}

void UI_Constructor::spotCmd(CommandDetail const &cmd) {
    if (!m_config.spot_to_reporting_networks() ||
        (m_config.spot_blacklist().contains(cmd.from) ||
         m_config.spot_blacklist().contains(Radio::base_callsign(cmd.from))))
        return;

    QString cmdStr = cmd.cmd;

    if (!cmdStr.trimmed().isEmpty()) {
        cmdStr = Varicode::lstrip(cmd.cmd);
    }

    Q_EMIT spotClientEnqueueCmd(cmdStr, cmd.from, cmd.to, cmd.relayPath,
                                cmd.text, cmd.grid, cmd.extra, cmd.submode,
                                cmd.dial, cmd.offset, cmd.snr);
}

// KN4CRD: @APRSIS CMD :EMAIL-2  :email@domain.com booya{1
void UI_Constructor::spotAprsCmd(CommandDetail const &cmd) {
    if (!m_config.spot_to_reporting_networks())
        return;
    if (!m_config.spot_to_aprs())
        return;
    if (m_config.spot_blacklist().contains(cmd.from) ||
        m_config.spot_blacklist().contains(Radio::base_callsign(cmd.from)))
        return;

    if (cmd.cmd != " CMD")
        return;

    qCDebug(mainwindow_js8)
        << "APRSISClient Enqueueing Third Party Text" << cmd.from << cmd.text;

    auto by_call = APRSISClient::replaceCallsignSuffixWithSSID(
        m_config.my_callsign(), Radio::base_callsign(m_config.my_callsign()));
    auto from_call = APRSISClient::replaceCallsignSuffixWithSSID(
        cmd.from, Radio::base_callsign(cmd.from));

    // we use a queued signal here so we can process these spots in a network
    // thread to prevent blocking the gui/decoder while waiting on TCP
    emit aprsClientEnqueueThirdParty(by_call, from_call, cmd.text);
}

void UI_Constructor::spotAprsGrid(int dial, int offset, int snr,
                                  QString callsign, QString grid) {
    if (!m_config.spot_to_reporting_networks())
        return;
    if (!m_config.spot_to_aprs())
        return;
    if (m_config.spot_blacklist().contains(callsign) ||
        m_config.spot_blacklist().contains(Radio::base_callsign(callsign)))
        return;
    if (grid.length() < 4)
        return;

    Frequency frequency = dial + offset;

    auto comment = QString("%1MHz %2dB")
                       .arg(Radio::frequency_MHz_string(frequency))
                       .arg(Varicode::formatSNR(snr));
    if (callsign.contains("/")) {
        comment = QString("%1 %2").arg(callsign).arg(comment);
    }

    auto by_call = APRSISClient::replaceCallsignSuffixWithSSID(
        m_config.my_callsign(), Radio::base_callsign(m_config.my_callsign()));
    auto from_call = APRSISClient::replaceCallsignSuffixWithSSID(
        callsign, Radio::base_callsign(callsign));

    // we use a queued signal here so we can process these spots in a network
    // thread to prevent blocking the gui/decoder while waiting on TCP
    emit aprsClientEnqueueSpot(by_call, from_call, grid, comment);
}

void UI_Constructor::pskLogReport(QString const &mode, int const dial,
                                  int const offset, int const snr,
                                  QString const &callsign, QString const &grid,
                                  QDateTime const &utcTimestamp) {
    if (!m_config.spot_to_reporting_networks() ||
        (m_config.spot_blacklist().contains(callsign) ||
         m_config.spot_blacklist().contains(Radio::base_callsign(callsign))))
        return;

    Q_EMIT pskReporterAddRemoteStation(callsign, grid, dial + offset, mode, snr,
                                       utcTimestamp);
}

// [audit L1, 2026-10-14] The 30 m WSPR guard band, ONE authority for the
// once-per-second guard below and for keying points that do not wait for
// it (the un-slotted JTTY send keys as soon as text is staged).
bool UI_Constructor::inWsprGuardBand() const {
    Frequency const onAirFreq = m_freqNominal + freq();
    return 10139900 <= onAirFreq && onAirFreq <= 10140320;
}

void UI_Constructor::refuseToSendIn30mWSPRBand() {
    if (m_transmitting or m_auto or m_tune) {
        m_dateTimeLastTX = DriftingDateTime::currentDateTimeLocal();

        // Don't transmit another mode in the 30 m WSPR sub-band
        Frequency onAirFreq = m_freqNominal + freq();

        // qCDebug(mainwindow_js8) << "transmitting on" << onAirFreq;

        if (inWsprGuardBand()) {
            qCWarning(mainwindow_js8)
                << "QRG" << onAirFreq
                << "found to be in WSPR guard band 10139.9 - 10140.32 kHz "
                   "where this programm will not transmit, so  canceling all "
                   "transmissions.";
            m_isTimeToSend = false;
            if (m_auto)
                auto_tx_mode(false);
            if (m_hb_loop->isActive()) {
                qWarning() << "[HAIL-DIAG] loop cancelled: WSPR guard band";
                m_hb_loop->onLoopCancel();
            }
            if (m_cq_loop->isActive()) {
                m_cq_loop->onLoopCancel();
            }
            if (onAirFreq != m_onAirFreq0) {
                m_onAirFreq0 = onAirFreq;
                QTimer::singleShot(0, [this] {
                    JS8MessageBox::warning_message(
                        this, tr("WSPR Guard Band"),
                        tr("Please choose another Tx frequency."
                           " The app will not knowingly transmit another"
                           " mode in the WSPR sub-band on 30m."));
                });
            }
        }
    }
}

// [operator 2026-10-25] flrig PTT reservation, see mainwindow.h. Only for
// the FLRig radio type; asynchronous (never waits on flrig, never blocks
// the GUI). The XML-RPC call goes straight to flrig: Hamlib's FLRig driver
// has no way to send it.
// CHOSEN constants, not measured on air. Lead [operator 2026-10-25, "can
// we make it 1 sec?"]: the reservation has to reach flrig through its one
// request thread (possibly behind another program's live radio read) AND
// the radio exchange in progress has to finish -- on a 4800-9600 baud
// radio each can take 100-200 ms; 1 s covers both with room. The bench and
// the IC-7300 were fully served at 300 ms. Length: the lead plus the PTT
// request's own trip through the radio thread and Hamlib, inside flrig's
// 2 s cap. The unkey lead is TX_SWITCHOFF_DELAY (200 ms), not this.
static constexpr int kFlrigReserveMs = 1500;
static constexpr double kFlrigReserveLeadS = 1.0;

void UI_Constructor::flrigReservePtt(char const *why) {
    if (m_flrigReserveState < 0 || !m_config.rig_is_flrig())
        return;
    // Hamlib's FLRig driver defaults to 127.0.0.1:12345 when the Network
    // Server box is empty; so do we
    QString hostPort = m_config.rig_network_port().trimmed();
    if (hostPort.isEmpty())
        hostPort = QStringLiteral("127.0.0.1:12345");
    QUrl const url(QStringLiteral("http://%1/RPC2").arg(hostPort));
    if (!url.isValid() || url.host().isEmpty())
        return;
    if (!m_flrigNam)
        m_flrigNam = new QNetworkAccessManager(this);
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArray("text/xml"));
    req.setTransferTimeout(1000);
    QByteArray const body =
        "<?xml version=\"1.0\"?><methodCall><methodName>rig.reserve_ptt"
        "</methodName><params><param><value><i4>" +
        QByteArray::number(kFlrigReserveMs) +
        "</i4></value></param></params></methodCall>";
    QNetworkReply *reply = m_flrigNam->post(req, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, why]() {
        reply->deleteLater();
        QByteArray const r = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            // flrig not reachable right now: nothing decided, try again later
            qWarning() << "[FLRIG-RESERVE]" << why << "not delivered:"
                       << reply->errorString();
            return;
        }
        if (r.contains("<fault>")) {
            // a stock flrig: no such method -- stop asking
            m_flrigReserveState = -1;
            qWarning() << "[FLRIG-RESERVE] this flrig has no rig.reserve_ptt"
                          " (not the Subspace build); not asked again until"
                          " the settings change";
            return;
        }
        if (m_flrigReserveState == 0)
            qWarning() << "[FLRIG-RESERVE] flrig accepts rig.reserve_ptt";
        m_flrigReserveState = 1;
        qCDebug(mainwindow_js8) << "[FLRIG-RESERVE]" << why << "reserved";
    });
}

// [txpending 2026-11-11] TX.PENDING (_ID -1): PENDING true with KEYUP_IN_MS,
// relative because a client's clock is not ours (DriftingDateTime); false
// only after a true. The client lets a true lapse after the key-up time.
void UI_Constructor::announceTxPending(bool pending, qint64 keyupInMs) {
    if (!pending && !m_txPendingAnnounced) return;
    m_txPendingAnnounced = pending;
    if (pending) {
        qWarning() << "[TX-PENDING] announced, key-up in" << keyupInMs << "ms";
        sendNetworkMessage("TX.PENDING", "",
                           {{"_ID", QVariant(-1)},
                            {"PENDING", true},
                            {"KEYUP_IN_MS", QVariant(keyupInMs)}});
    } else {
        sendNetworkMessage("TX.PENDING", "",
                           {{"_ID", QVariant(-1)}, {"PENDING", false}});
    }
}

// [study askgrant 2026-11-20] TX.ASK (_ID -1) with ASKING false: the message
// that waited no longer asks, or the granted message is over. Sent once.
// [study replywait 2026-11-21] The end report of a granted message says how
// long its reply is waited for (REPLY_MS, 0 = none); the client keeps the
// radio ours for that long.
void UI_Constructor::askEnd(char const *why, int replyMs) {
    qint64 const id = m_askWaitingId != 0 ? m_askWaitingId : m_askGrantedId;
    if (id == 0) return;
    bool const granted = m_askGrantedId != 0;
    if (!granted) replyMs = 0;
    qWarning() << "[TX-ASK]" << id
               << (granted ? "granted message over:" : "no longer asks:")
               << why << "reply wait" << replyMs << "ms";
    m_askWaitingId = m_askGrantedId = 0;
    m_askWaitReason.clear();
    m_replyWaitId = replyMs > 0 ? id : 0;
    m_replyWaitUntil.setRemainingTime(replyMs);
    QVariantMap params{{"_ID", QVariant(-1)},
                       {"ASK_ID", QVariant(id)},
                       {"ASKING", false}};
    if (granted) params["REPLY_MS"] = QVariant(replyMs);
    sendNetworkMessage("TX.ASK", "", params);
}

// [study replywait 2026-11-21, operator: a message that expects a reply
// keeps the radio for its reply allowance] THE one place that says whether
// a message just sent expects a reply, and for how long from the end of our
// transmission. Expects one (operator's choice 2026-11-21): a CQ; a directed
// command the addressed station answers by itself (Varicode's autoreply
// set: the queries, and MSG / MSG TO: which draw an ACK). Expects none:
// ACK and NACK (they are replies), a heartbeat, plain text, and a relayed
// message (CHOSEN for this study: its answer returns over several hops,
// minutes later, see kQCallReplyWindowMs). The time is the one-frame reply
// budget every other reply wait uses (ChunkedArq::ackTimeoutMsForSubmode);
// a reply longer than one frame renews it frame by frame (replyWait).
int UI_Constructor::replyWaitMsFor(QString const &sent) const {
    QString msg = sent.toUpper().simplified();
    static QRegularExpression const kSelfPrefix{
        QStringLiteral(R"(^[A-Z0-9/]+:\s*)")};
    if (auto const pm = kSelfPrefix.match(msg); pm.hasMatch())
        msg = msg.mid(pm.capturedLength()).trimmed();
    int const budget = ChunkedArq::ackTimeoutMsForSubmode(m_nSubMode);
    QString body = msg;
    if (body.startsWith(QStringLiteral("@ALLCALL ")))
        body = body.mid(9);
    if (Varicode::startsWithCQ(body))
        return budget;
    QString const to = msg.section(' ', 0, 0);
    if (to.isEmpty() || to.contains('>'))
        return 0;
    if (to.endsWith('?')) // "CALL?", the short form of SNR?
        return budget;
    QStringList const words = msg.section(' ', 1).split(' ', Qt::SkipEmptyParts);
    for (int n = qMin(2, int(words.size())); n >= 1; --n) {
        QString const cmd = ' ' + words.mid(0, n).join(' ');
        if (!Varicode::isCommandAllowed(cmd))
            continue;
        if (cmd == QStringLiteral(" ACK") || cmd == QStringLiteral(" NACK"))
            return 0;
        return Varicode::isCommandAutoreply(cmd) ? budget : 0;
    }
    return 0;
}

// While a reply wait stands: a frame addressed to us came in (more: the
// wait runs one more budget from now, so a reply of several frames is heard
// to its end), or a whole message addressed to us is in (over). Nothing is
// sent when no wait stands, so every caller may call unconditionally.
void UI_Constructor::replyWait(bool more, char const *why) {
    if (m_replyWaitId == 0) return;
    qint64 const id = m_replyWaitId;
    int ms = 0;
    if (m_replyWaitUntil.hasExpired()) {
        m_replyWaitId = 0;
        return; // the client's own clock ended it
    }
    if (more) {
        ms = ChunkedArq::ackTimeoutMsForSubmode(m_nSubMode);
        m_replyWaitUntil.setRemainingTime(ms);
    } else {
        m_replyWaitId = 0;
    }
    qWarning() << "[TX-ASK]" << id << "reply wait:" << why << ms << "ms";
    sendNetworkMessage("TX.REPLY", "",
                       {{"_ID", QVariant(-1)},
                        {"ASK_ID", QVariant(id)},
                        {"REPLY_MS", QVariant(ms)}});
}

void UI_Constructor::prepareSending(qint64 nowMS) {
    // TX Duration in seconds.
    const double tx_duration = JS8::Submode::txDuration(m_nSubMode);
    const unsigned periodMS = JS8::Submode::periodMS(m_nSubMode);
    const double period = periodMS / 1000.0;

    const double seconds_into_the_period = (nowMS % periodMS) / 1000.0;
    const double tx_delay = m_TxDelay;

    const bool time_is_in_tx_delay =
        (period - tx_delay) <= seconds_into_the_period;

    // Are we during the time we might be sending?
    const bool m_timeToSend = ((0 <= seconds_into_the_period) and
                               (seconds_into_the_period < tx_duration)) or
                              time_is_in_tx_delay or m_tune;

    auto const msgLength = QStringView(m_nextFreeTextMsg).trimmed().length();

    // TODO: stop
    if (msgLength == 0 && !m_tune) {
        if (m_nSubMode == Varicode::JS8CallFT2 && m_btxok)
            qWarning() << "[FT2-TX] prepareSending: msgLength=0, stopping TX"
                        << "btxok=" << m_btxok << "iptt=" << m_iptt
                        << "auto=" << m_auto;
        this->stopTxMechanical();
    }

    double const fraction_of_tx_slot = seconds_into_the_period / period;

    // Period-aligned TX only: lateThreshold = 0 for every mode, so the
    // start branch below fires only when time_is_in_tx_delay is true
    // (i.e. within the tx_delay window just before the next period
    // boundary). Legacy behavior permitted mid-period TX starts with
    // large lateThreshold values (~0.83 for Normal mode) -- that was
    // always an alignment hazard for synchronous decode, and since
    // Build 88b's WAIT-NEXT-PERIOD silent-frames injection in
    // Modulator::start it became a hard failure: prepareSending would
    // start the TX mid-period, Modulator would queue silence until the
    // next boundary, prepareSending would kill the TX when
    // seconds_into_the_period exceeded tx_duration of the CURRENT
    // period, and the real audio never got a chance to play. SV1UY's
    // 2026-04-21 17:42Z log captured this end-to-end (11.5 s of
    // silent on-air "TX"). Forcing period-aligned start eliminates
    // both the old alignment hazard and the post-88b silence-TX bug.
    // The unused JS8::Submode::computeRatio / ratio value remains
    // available if future logic wants to distinguish modes, but no
    // mode currently needs a non-zero lateThreshold.
    float lateThreshold = 0.0f;
    (void)JS8::Submode::computeRatio(m_nSubMode, m_TRperiod);

    // FT2 per-period diagnostic: log once per period at the TX delay window
    if (m_nSubMode == Varicode::JS8CallFT2 && time_is_in_tx_delay &&
        m_iptt == 0 && !m_tune) {
        qCDebug(mainwindow_js8) << "[FT2-TX] prepareSending state:"
                    << "sec=" << seconds_into_the_period
                    << "timeToSend=" << m_timeToSend
                    << "btxok=" << m_btxok
                    << "iptt=" << m_iptt
                    << "auto=" << m_auto
                    << "transmitting=" << m_transmitting
                    << "msgLen=" << msgLength
                    << "msg=" << m_nextFreeTextMsg.left(20);
    }

    // Subspace + ARQ TX-gate FULL relax (authorized 2026-06-05,
    // re-refined 2026-06-05 after operator observed ACK-triggered chunk
    // TX still slipping to the next period boundary): when we're in
    // Subspace mode AND ARQ messaging is in flight, ignore BOTH
    // m_timeToSend (the tx_duration sliver of each cycle) AND the
    // fraction_of_tx_slot/lateThreshold check. ACK-triggered chunks
    // come in at arbitrary moments in the cycle — the previous 0.1×
    // cycle clamp meant any ACK landing past 375 ms into the cycle
    // had to wait for the next boundary (3+ s wasted). For ARQ the
    // back-to-back risk that motivated the clamp is moot — each chunk
    // is separated by a full ACK round-trip anyway. Modulator's own
    // ARQ-RELAX path already inserts only the minimum startDelayMS
    // pad on this side of the boundary, so an arbitrary-time start
    // is air-safe.
    // Gate the relax on an actually-in-flight session, not on the
    // toggle alone (2026-06-08 tightening, per operator request).
    // Earlier code keyed on m_chunkedArq->arqInProgress() — which is
    // really just the menu/button toggle state. With ARQ enabled and
    // no session in flight, even a plain HAIL would TX via the
    // arbitrary-time arqFullRelax path; while that's air-safe per the
    // earlier audit, it widens the window for unwanted interactions
    // with the receiver's dedup layers and (theoretically) leaves no
    // period-aligned-spacing safety net for non-ARQ traffic. Now: the
    // relax only kicks in when there's an actual chunked super-message
    // in flight (m_sends or m_recv.assemblies non-empty). All other
    // FT2 TX (HAILs, autoreplies, plain directed messages) goes the
    // period-aligned path even when ARQ is enabled but idle.
    // [ARQ TX TIMING TEST — conditional compilation 2026-06-09]
    // Defined  = async TX path (PTT fires immediately on ACK arrival,
    //            no period-boundary wait — current default behaviour)
    // Undefined = period-aligned TX path (PTT only fires at period
    //            boundary, like legacy synchronous modes)
    // Toggle here AND in JS8_Mode/Modulator.cpp must match. Recompile
    // required (this is intentional — runtime certainty about which
    // path is in the binary).
    //
// [BUILD 297] Relaxed TX re-enabled. Build 296 confirmed the failure
// mode IS related to relaxed TX, but later analysis showed the
// difference was the pre-silence pad amount (100ms relaxed vs
// 200-300ms non-relaxed), not the off-boundary timing itself. Build
// 297 unifies the pad at 250ms in Modulator.cpp for BOTH modes, so
// relaxed TX now puts the same amount of silence before the Costas
// as non-relaxed. Expected: relaxed mode now decodes reliably too.
// [BUILD 334 TODO #72 CLOSED] Async ARQ TX enabled on ALL platforms.
// The build-309 Linux platform gate is removed: the "Linux async
// frame loss" was never the TX audio stack — it was the receiver's
// input pipeline discarding the partial downsample block at every
// 60 s period wrap (Detector::writeData, inherited from WSJT-X;
// see Detector.cpp for the full story). Aligned traffic dodged the
// discard by arithmetic (16 x 3.75 s = 60 s); async traffic walked
// into it. With the discard removed (build 334), async transfers
// run clean on Linux: 22/22 chunks, zero retries, wired A/B
// 2026-07-14. Also fixed en route: PulseAudio tail truncation
// (Modulator 250 ms post-roll) and position-keyed decode dedup.
#define ARQ_TX_ASYNC 1
    //
    // ^^ Comment-out the #define line above for the period-aligned
    //    test build. Uncomment for the async build.
#ifdef ARQ_TX_ASYNC
    bool const arqFullRelax = (m_nSubMode == Varicode::JS8CallFT2) &&
                              m_chunkedArq && m_chunkedArq->hasActiveSession();
#else
    // Period-aligned ARQ TX: arqFullRelax forced false, so the PTT
    // condition falls through to the standard period-aligned path
    // (m_timeToSend && fraction<lateThreshold || time_is_in_tx_delay).
    bool const arqFullRelax = false;
#endif
#ifdef JS8_ENABLE_JTTY
    // [JTTY] A JTTY message is un-slotted: key up as soon as it is
    // ready, as an ARQ frame does.
    bool const jttyAsync = (m_nSubMode == Varicode::JS8CallJTTY);
#else
    bool const jttyAsync = false;
#endif

    // Per-PTT interval gate (2026-06-06, build arq-interval). The
    // earlier 100 ms cooldown produced occasional cut-short cycles
    // (PTT at sec 3.618 → next PTT 2.83 s later, only 312 ms of on-
    // air silence between waveforms). Earlier 750 ms post-stopTx
    // cooldown drove τ to the tx_delay window but per-cycle length
    // still depended on τ via the period-anchored stopTx.
    //
    // Operator spec: "nominal 3.75 s period, no lengthening, no cut-
    // shorts." The clean way to enforce that is to gate on the
    // interval since the LAST PTT, not since the last stopTx. Every
    // cycle becomes ≥ 3.75 s (one Subspace period), regardless of
    // where in the period the previous frame landed. Air silence
    // becomes a consistent ~1.13 s every frame, matching the natural
    // period-aligned non-ARQ cadence the operator confirmed decodes
    // reliably.
    constexpr qint64 MIN_ARQ_PTT_INTERVAL_MS = 3750;  // build 302 (rxStdCycle): back to standard 3.75s to rule out dead-time effect
    bool const arqIntervalOK = !m_lastTxStartTime.isValid() ||
        m_lastTxStartTime.msecsTo(DriftingDateTime::currentDateTimeUtc())
            >= MIN_ARQ_PTT_INTERVAL_MS;

    // [study askgrant 2026-11-20] Ask before transmitting. While the asking
    // is on (TX.SET_ASK, a lease the Arbiter renews), the first frame of a
    // message does not key until TX.GRANT names its ASK_ID; the grant covers
    // every frame of the message and ends in stopTxMechanical. Not asked:
    // any frame while an ARQ session is in flight or being negotiated
    // (operator 2026-11-20: ARQ is not part of the scheme yet).
    // [study tuneask 2026-11-24, operator: "make tune ask"; WM8Q 11-24
    // 18:39:35Z, four Tune presses keyed with no ask] Tune asks as a message
    // does: it is a transmission. The pressed Tune waits here (key-up in 0 ms:
    // it keys the moment it is granted), the grant ends when Tune ends
    // (end_tuning -> stopTxMechanical), and un-pressing a waiting Tune takes
    // the ask back the same way. [tunemsg 2026-12-05, TODO #381] A Tune is
    // refused while a message waits or is being sent (on_tuneButton_clicked),
    // so a Tune never runs inside a message's ask. (Before: "a Tune pressed
    // while a message waits or is granted uses that message's ask".)
    // No Arbiter: the lease runs out, the waiting frame keys at its slot as
    // before, and the ask is taken back. While a frame waits for its grant
    // there is no flrig reservation and no TX.PENDING: nothing is claimed
    // before the grant.
    // [study arqask 2026-11-27, operator's rule, TODO 370: "we have to check
    // with arbiter to start the negotiation phase of ARQ", "each ACK asks by
    // itself"; WM8Q 19:23:14Z, "K9AVT QUERY ARQ?" keyed with no ask because
    // the negotiating flag was already up] Not asked: only the frames of OUR
    // send session (negotiation included) AFTER its first key-up was granted.
    // That first key-up -- the capability query, or the first chunk when the
    // peer's level is known -- asks as any message does. From then on the
    // Arbiter holds the others by our reported state (STATION.GET_BUSY
    // arq_negotiating / arq_tx), so the session keeps the radio to its end.
    // An INCOMING transfer exempts nothing: each ACK / NACK, and anything
    // else sent meanwhile, asks. (Before: hasActiveSession() || negotiating,
    // which was also true while we only received.)
    // [Build 530 arqsession; WM8Q 2026-11-29 20:45:11Z, a file send keyed
    // with no ask: the send before it had been halted, and the "entered
    // under a grant" flag, cleared only here, was still up because this
    // code does not run while idle] The grant is remembered by the SESSION
    // it was given to (ChunkedArq::txSessionSerial, new for every session):
    // a later session can never take it over, whatever ran in between.
    quint64 const arqSession =
        m_chunkedArq ? m_chunkedArq->txSessionSerial() : 0;
    bool const arqOurs = arqSession != 0;
    bool const askArq = arqOurs && m_arqGrantedSession == arqSession;
    bool const askWanted = m_tune || msgLength > 0;
    bool const askApplies = !m_askLease.hasExpired() && !askArq && askWanted;
    if (m_iptt == 0 && askApplies && m_askGrantedId == 0 &&
        m_askWaitingId == 0) {
        m_askWaitingId = ++m_askSerial;
        m_replyWaitId = 0; // [study replywait] we send again: that wait is over
        qint64 const keyupInMs =
            (m_tune || arqFullRelax || jttyAsync || time_is_in_tx_delay)
                ? 0
                : std::llround((period - tx_delay - seconds_into_the_period) *
                               1000.0);
        qWarning() << "[TX-ASK]" << m_askWaitingId
                   << (m_tune ? "asks (Tune), key-up in" : "asks, key-up in")
                   << keyupInMs << "ms";
        sendNetworkMessage("TX.ASK", "",
                           {{"_ID", QVariant(-1)},
                            {"ASK_ID", QVariant(m_askWaitingId)},
                            {"ASKING", true},
                            {"KEYUP_IN_MS", QVariant(keyupInMs)}});
    } else if (m_askWaitingId != 0 && !askApplies && askWanted) {
        askEnd(m_askLease.hasExpired() ? "the asking ran out, the frame keys at its slot"
                                       : "ARQ began");
    }
    bool const askOk = !askApplies || m_askGrantedId != 0;

    // [operator 2026-10-25] flrig PTT reservation, slotted sends: a slotted
    // key-up happens at (period - tx_delay) into the period, so it can be
    // announced kFlrigReserveLeadS ahead -- once per slot.
    if (m_iptt == 0 && askOk && msgLength > 0 && !m_tune && !arqFullRelax &&
        !jttyAsync && !time_is_in_tx_delay && !m_pttHeldBetweenFrames &&
        period - tx_delay - kFlrigReserveLeadS <= seconds_into_the_period) {
        qint64 const slot = nowMS / periodMS;
        if (slot != m_flrigReservedSlot) {
            m_flrigReservedSlot = slot;
            flrigReservePtt("key-up");
        }
    }

    // [txpending 2026-11-11] Tell API clients (the Arbiter) of a slotted send
    // as soon as its frame waits, so another program can be held before we
    // key: W8UFO 10 Nov 19:48:44, VarAC keyed 185 ms before our slot and the
    // Arbiter, told only at our key-up, could hold no one; the frame had
    // been waiting 2.8 s. The flrig reservation's 1 s lead is too short for
    // VarAC (~1 s to obey its cluster lock), and it is sent only with flrig.
    // Not for un-slotted sends (ARQ relax, JTTY, Tune): they key at once and
    // RIG.PTT is their notice. Never while TX is off: a held station sends
    // nothing, so it claims nothing.
    if (m_iptt == 0 && askOk && msgLength > 0 && !m_tune && !arqFullRelax &&
        !jttyAsync && ensureCanTransmit()) {
        qint64 const slot = nowMS / periodMS;
        if (!m_txPendingAnnounced || slot != m_txPendingSlot) {
            m_txPendingSlot = slot;
            announceTxPending(
                true, std::max<qint64>(
                          0, std::llround((period - tx_delay -
                                           seconds_into_the_period) * 1000.0)));
        }
    } else {
        announceTxPending(false);
    }

    // Floor-loophole fix (2026-06-09): when arqFullRelax is in effect,
    // the second OR-clause (period-aligned via m_timeToSend +
    // time_is_in_tx_delay) MUST also respect arqIntervalOK. Without
    // this, every other PTT in an ARQ session lands ~60-700ms below
    // the 3750ms floor because the period boundary races ahead of the
    // interval gate. Observed sawtooth pattern 2026-06-09: ~3690ms /
    // ~3795ms alternation, worst case 2997ms (~750ms under floor).
    // Non-ARQ TX (arqFullRelax=false) keeps original period-aligned
    // behaviour unchanged — the AND-with-arqIntervalOK only short-
    // circuits the floor enforcement when ARQ is active anyway.
    if (m_iptt == 0 && askOk &&
        (m_tune || (arqFullRelax && msgLength > 0 && arqIntervalOK) ||
         // [audit L1] the un-slotted JTTY send keys at once, ahead of
         // the once-per-second WSPR guard: it checks the band itself
         (jttyAsync && msgLength > 0 && !inWsprGuardBand()) ||
         (m_timeToSend &&
          (fraction_of_tx_slot < lateThreshold || time_is_in_tx_delay) &&
          0 < msgLength &&
          (!arqFullRelax || arqIntervalOK)))) {
        // This signals the transmitter to switch to sending.
        // When that has happened, we get a callback from
        // handle_transceiver_update, which will start the audio.
        if (m_nSubMode == Varicode::JS8CallFT2) {
            qint64 const msSinceLastTx =
                m_lastTxStartTime.isValid()
                    ? m_lastTxStartTime.msecsTo(
                        DriftingDateTime::currentDateTimeUtc())
                    : qint64{-1};
            qWarning() << "[FT2-TX] prepareSending: m_iptt 0→1, emitPTT(true)"
                        << "secInPeriod=" << seconds_into_the_period
                        << "txDelay=" << time_is_in_tx_delay
                        << "lateThreshold=" << lateThreshold
                        << "arqFullRelax=" << arqFullRelax
                        << "arqIntervalOK=" << arqIntervalOK
                        << "msSinceLastTx=" << msSinceLastTx;
        }
        // [operator 2026-10-25] No flrig reservation at the moment of keying
        // (ARQ, JTTY, Tune, Send pressed inside the lead): measured on the
        // IC-7300 (20:24:10Z), the reservation reached flrig 57 ms AFTER the
        // PTT -- Hamlib's open connection is faster than a separate request
        // -- and then only paused flrig's polling for nothing. Reservations
        // are sent only where there is a real lead (slotted key-ups above,
        // every unkey in stopTx).
        m_flrigUnkeyReserved = false; // this transmission's unkey: not yet
        // [operator 2026-10-25, MEASURED on the IC-7300 via flrig's trace,
        // Hold PTT off] A JTTY piece keys the NEXT piece ~120 ms after it
        // ends, but its PTT release (stopTx2, TX_SWITCHOFF_DELAY = 200 ms
        // after stopTx) was still pending and fired anyway: piece 2's key
        // was a no-op (PTT still on) and the release then unkeyed the radio
        // for piece 2's whole 30 s; piece 3 was cut 0.14 s in. Only the
        // first 80-character piece of any JTTY message went on the air --
        // the "cut off messages". A key-up cancels a release still pending:
        // the radio is still keyed and stays keyed, exactly as Hold PTT
        // does. JS8 frames (1.6 s apart) never reach this: their release
        // has always fired first. Halt clears the message, so no key-up
        // follows it to cancel its release.
        if (pttReleaseTimer.isActive()) {
            pttReleaseTimer.stop();
            qWarning() << "[TX-PTT] key-up while the previous release was"
                          " pending: release cancelled, PTT stays on";
        }
        // [study arqask] our ARQ session's first key-up went out under a
        // grant: its later frames no longer ask (see askArq above).
        if (arqOurs && m_askGrantedId != 0 &&
            m_arqGrantedSession != arqSession) {
            m_arqGrantedSession = arqSession;
            qWarning() << "[TX-ASK]" << m_askGrantedId
                       << "ARQ session" << arqSession
                       << "entered under this grant; its later"
                          " frames do not ask";
        }
        m_iptt = 1;
        m_generateAudioWhenPttConfirmedByTX = true;
        // [GATE MISMATCH FIX 2026-06-16 build 289]
        // Synchronize the Modulator's m_arqRelax flag to THIS PTT's
        // actual gate decision (session-active state), not to the ARQ
        // button toggle. Pre-build-289 the flag was wired to the
        // button toggle via setArqRelax(checked), which left non-ARQ
        // TX (hails, autoreplies, plain directed messages) routing
        // through the ARQ-RELAX branch in Modulator::start whenever
        // the ARQ button was on — bypassing period alignment for
        // ostensibly period-aligned TX. The caller (this site) knows
        // the actual decision via `arqFullRelax`; pushing it to the
        // Modulator here means the Modulator picks the correct
        // alignment path per-TX.
        if (m_modulator) {
            m_modulator->setArqRelax(arqFullRelax);
        }
        setRig();
        setXIT(freq());
        emitPTT(true);
        // [ARQ TX TIMING ASYNC-FINISH STALE-SENTINEL FIX 2026-06-10 (build 231)]
        // Reset the Modulator's audio-cadence sentinels SYNCHRONOUSLY at
        // PTT-up so the next guiUpdate poll sees -1 (not started) for the
        // new cycle. Otherwise the previous frame's stale audioStartedMs
        // value (>0) causes stopTx to fire instantly on every-other PTT,
        // producing "transmit, skip period, transmit, skip period" —
        // protocol thinks each skipped frame was sent and advances the
        // queue, so receiver gets every OTHER frame. (Modulator::start()
        // also resets these inside the queued slot — this synchronous
        // call ensures the reset happens BEFORE the poll, not after.)
        if (m_modulator) {
            m_modulator->resetCadenceCapture();
        }
    }

    // Stop transmitting when the time window expires.
    if (!m_timeToSend and !m_tune)
        m_btxok = false;

    // Calculate Tx tones when needed
    if ((m_iptt == 1 && m_iptt0 == 0) || m_restart) {
        //----------------------------------------------------------------------

        copyMessage(m_nextFreeTextMsg, message);

        if (m_lastMessageSent != m_currentMessage ||
            m_lastMessageType != m_currentMessageType) {
            m_lastMessageSent = m_currentMessage;
            m_lastMessageType = m_currentMessageType;
        }

        m_currentMessageType = 0;

        if (m_tune) {
            itone[0] = 0;
        }
#ifdef JS8_ENABLE_JTTY
        else if (m_nSubMode == Varicode::JS8CallJTTY) {
            // [JTTY] One continuous waveform for the whole message
            // (1-16 frames: 13 sync + 46 data symbols each, 1536
            // samples per symbol at 48 kHz = 384 at 12 kHz), staged
            // through the Modulator's full-frame override. From here
            // on the cycle runs exactly as a Subspace frame does. The
            // queue entry (built by buildJttyFrames) is the whole
            // message, so it is read from m_nextFreeTextMsg, not from
            // the 28-byte frame buffer.
            QString const jttyText = m_nextFreeTextMsg.trimmed();
            std::vector<JTTY::SourceFrame> frames;
            int const nframes =
                JTTY::packJtty(jttyText.toStdString(), frames);
            if (nframes > 0 && m_modulator) {
                int const nsym = JTTY::FRAME_SYMBOLS * nframes;
                int const nsps = 1536;
                std::vector<int> tones(nsym);
                JTTY::genJttyFrames(frames.data(), nframes, tones.data());
                QVector<float> wave(nsym * nsps);
                JTTY::genJttyWave(tones.data(), nsym, nsps, 2.0f, 48000.0f,
                                  static_cast<float>(freq() + m_XIT),
                                  nullptr, wave.data(), 0,
                                  static_cast<int>(wave.size()));
                qCWarning(mainwindow_js8)
                    << "[JTTY-TX] staged" << nframes << "frames,"
                    << wave.size() << "samples (" << (wave.size() / 48)
                    << "ms) at" << (freq() + m_XIT) << "Hz:" << jttyText;
                m_modulator->setFullFrameBoltWaveform(std::move(wave));
            } else {
                // Cannot happen for text buildJttyFrames produced. If it
                // did, the Modulator plays silence and the cycle ends on
                // its 5 s safety cap, not at once (audit L4): with no
                // waveform the audio-end poll never fires.
                qCWarning(mainwindow_js8)
                    << "[JTTY-TX] nothing staged: packJtty returned"
                    << nframes << "for" << jttyText;
            }
            std::fill_n(std::begin(msgsent), 22, ' ');
            copyMessage(jttyText, msgsent, 22);
            msgibits = m_i3bit;
            msgsent[22] = 0;
            m_currentMessage = jttyText;
            m_currentMessageBits = msgibits;
        }
#endif
#ifdef JS8_ENABLE_FT2
        else if (m_nSubMode == Varicode::JS8CallFT2) {
            // FT2 native 72-bit framing: encode JS8 varicode frame
            // into 77-bit FT2 payload (72 data + 5 metadata bits).
            QString frame = QString::fromLatin1(message, 12);
            quint8 rem = 0;
            quint64 value = Varicode::unpack72bits(frame, &rem);

            // Build 77-bit array: bits 0-71 = JS8 frame, 72-74 = flags
            std::int8_t msgbits77[77] = {};
            for (int i = 0; i < 64; ++i)
                msgbits77[i] = (value >> (63 - i)) & 1;
            for (int i = 0; i < 8; ++i)
                msgbits77[64 + i] = (rem >> (7 - i)) & 1;
            if (m_i3bit & Varicode::JS8CallFirst) msgbits77[72] = 1;
            if (m_i3bit & Varicode::JS8CallLast)  msgbits77[73] = 1;
            if (m_i3bit & Varicode::JS8CallData)   msgbits77[74] = 1;
            // [TODO #107] Native-binary discriminator — wire bit 75.
            // Old receivers' reserved-bits garbage filter drops these
            // frames silently; upgraded receivers route them to the
            // binary reassembler. Bits 75-76 stay 0 for every other
            // frame type.
            if (m_i3bit & Varicode::JS8CallNativeBinary) msgbits77[75] = 1;

            ft2_encode_from_bits_c(msgbits77,
                         const_cast<int *>(reinterpret_cast<volatile int *>(itone)));

            // Generate the GFSK waveform at 48kHz
            ft2_gen_wave_c(
                const_cast<int *>(reinterpret_cast<volatile int *>(itone)),
                FT2_NUM_SYMBOLS, FT2_TX_NSPS, 48000.0f,
                static_cast<float>(freq() + m_XIT),
                ft2_txwave, FT2_NWAVE);
            ft2_txwave_len = FT2_NWAVE;

            // [BUILD 336 TODO #94] Visible Hail single-TX composite:
            // append both diag bolts back-to-back after the encoded
            // HAIL frame and stage the whole thing via the Modulator
            // full-frame override. One waveform → one PTT cycle → no
            // inter-frame re-key for CAT contention to swallow (the
            // old 3-cycle chain lost bolts on slow machines when the
            // per-frame PTT re-key got delayed past its window).
            // Idempotent under m_restart: re-staging builds the same
            // composite. m_visibleHailActive stays set until stopTx.
            if (m_visibleHailActive && m_modulator) {
                double const ft2BandMidHz = freq() + m_XIT + 62.5;
                auto const bolt =
                    SubspacePreamble::generateFullFrameBolt(ft2BandMidHz);
                QVector<float> composite;
                composite.reserve(ft2_txwave_len + 2 * bolt.size());
                composite.append(
                    QVector<float>(ft2_txwave,
                                   ft2_txwave + ft2_txwave_len));
                composite.append(bolt);
                composite.append(bolt);
                qWarning() << "[FT2-TX] Visible Hail: composite staged,"
                           << "hail=" << ft2_txwave_len
                           << "bolt=" << bolt.size() << "x2 total="
                           << composite.size() << "samples ("
                           << (composite.size() / 48) << "ms)";
                m_modulator->setFullFrameBoltWaveform(
                    std::move(composite));
            }

            // [TODO #107 Phase 2 DEBUG — remove before push] Burst
            // experiment: replace this PTT cycle's waveform with the
            // prebuilt 8-frame composite (same one-shot override the
            // Visible Hail uses; staged here so it binds to OUR
            // frame's cycle, not some autoreply's).
            if (m_v3BurstPending && m_modulator) {
                qWarning() << "[V3-TX] burst composite staged:"
                           << m_v3BurstWave.size() << "samples ("
                           << (m_v3BurstWave.size() / 48) << "ms)";
                m_modulator->setFullFrameBoltWaveform(
                    std::move(m_v3BurstWave));
                m_v3BurstWave.clear();
                m_v3BurstPending = false;
            }

            // Fill msgsent so the status label shows the TX message
            std::fill_n(std::begin(msgsent), 22, ' ');
            std::copy_n(std::begin(message), 12, std::begin(msgsent));
            msgibits = m_i3bit;
            msgsent[22] = 0;
            m_currentMessage = QString::fromLatin1(msgsent).trimmed();
            m_currentMessageBits = msgibits;

            qCDebug(mainwindow_js8) << "[FT2-TX] native frame:" << frame
                       << "bits=" << m_i3bit
                       << "itone[0..4]=" << itone[0] << itone[1]
                       << itone[2] << itone[3] << itone[4];

            emitTones();
        }
#endif
        else {
            // [TODO #107] Native-binary frames are Subspace-only by
            // construction — a mid-queue mode switch reaching here
            // with the flag set would feed raw bytes to the legacy
            // encoder as if they were a varicode frame. Strip + log.
            if (m_i3bit & Varicode::JS8CallNativeBinary) {
                qWarning() << "[V3-TX] native-binary frame reached the"
                              " legacy encoder (mode switch mid-queue?)"
                              " — flag stripped";
                m_i3bit &= ~Varicode::JS8CallNativeBinary;
            }
            JS8::encode(m_i3bit,
                        JS8::Costas::array(JS8::Submode::costas(m_nSubMode)),
                        message,
                        const_cast<int *>(reinterpret_cast<volatile int *>(
                            itone))); // XXX ick...

            std::fill_n(std::begin(msgsent), 22, ' ');
            std::copy_n(std::begin(message), 12, std::begin(msgsent));

            if (mainwindow_js8().isDebugEnabled()) {
                qCDebug(mainwindow_js8) << "-> msg:" << message;
                qCDebug(mainwindow_js8) << "-> bit:" << m_i3bit;
                for (int i = 0; i < 7; ++i)
                    qCDebug(mainwindow_js8)
                        << "-> tone" << i << "=" << itone[i];
                for (int i = JS8_NUM_SYMBOLS - 7; i < JS8_NUM_SYMBOLS; ++i)
                    qCDebug(mainwindow_js8)
                        << "-> tone" << i << "=" << itone[i];
            }

            msgibits = m_i3bit;
            msgsent[22] = 0;
            m_currentMessage = QString::fromLatin1(msgsent).trimmed();
            m_currentMessageBits = msgibits;

            emitTones();
        }

        if (m_tune) {
            m_currentMessage = "TUNE";
            m_currentMessageType = -1;
        }
        if (m_restart) {
            logTransmitEntry();
        }

        auto msg_parts = m_currentMessage.split(' ', Qt::SkipEmptyParts);
        if (msg_parts.size() > 2) {
            // clean up short code forms
            msg_parts[0].remove(QChar{'<'});
            msg_parts[1].remove(QChar{'>'});
        }

        if ((m_currentMessageType < 6 || 7 == m_currentMessageType) &&
            msg_parts.length() >= 3 &&
            (msg_parts[1] == m_config.my_callsign() ||
             msg_parts[1] == m_baseCall)) {
            int i1;
            bool ok;
            i1 = msg_parts[2].toInt(&ok);
            if (ok and i1 >= -50 and i1 < 50) {
                m_rptSent = msg_parts[2];
            } else {
                if (msg_parts[2].mid(0, 1) == "R") {
                    i1 = msg_parts[2].mid(1).toInt(&ok);
                    if (ok and i1 >= -50 and i1 < 50) {
                        m_rptSent = msg_parts[2].mid(1);
                    }
                }
            }
        }
        m_restart = false;
        //----------------------------------------------------------------------
    } else if (m_nSubMode == Varicode::JS8CallFT2 && m_iptt == 1 && !m_transmitting) {
        // DIAG BUILD 51: log only when tone-gen skipped AND not already transmitting (revert in Build 52)
        qWarning() << "[FT2-TX] TONE-GEN SKIPPED: m_iptt=" << m_iptt
                   << "m_iptt0=" << m_iptt0 << "m_restart=" << m_restart
                   << "m_transmitting=" << m_transmitting;
    }

    if (m_iptt == 1 && m_iptt0 == 0) {
        auto const &current_message = QString::fromLatin1(msgsent);
        if (m_config.watchdog() && current_message != m_msgSent0) {
            // new messages don't reset the idle timer :|
            // tx_watchdog (false);  // in case we are auto sequencing
            m_msgSent0 = current_message;
        }

        if (!m_tune) {
            logTransmitEntry();
        }

        // TODO: jsherer - perhaps an on_transmitting signal?
        m_lastTxStartTime = DriftingDateTime::currentDateTimeUtc();
        // Record wall-clock start of first frame for countdown display
        if (m_txFrameQueue.count() == m_txFrameCount - 1) {
            // First dequeue already happened, so queue is count-1
            m_txQueueStartTime = m_lastTxStartTime;
        }

        m_transmitting = true;
        // [TODO #331] the clear countdown keeps running through a send;
        // clearOutgoingNow defers while the box is busy
        // [BUILD 334] build-333 TX-SUPPRESS removed — the Detector
        // now captures continuously through our own TX (pre-333
        // behavior); the ring splice it created broke async ARQ
        // reception adjacent to our transmissions. Waterfall still
        // doesn't paint own TX (dataSink gate + WideGraph pause).
        transmitDisplay(true);
        statusUpdate();

        // Start modulator immediately rather than waiting for async PTT
        // callback. The rig may not reliably report PTT off→on transitions
        // between cycles, especially for short-period modes.
        m_generateAudioWhenPttConfirmedByTX = false;
        transmit();
    } else if (m_nSubMode == Varicode::JS8CallFT2 && m_iptt == 1 && !m_transmitting) {
        // DIAG BUILD 51: log only when transmit skipped AND not already transmitting (revert in Build 52)
        qWarning() << "[FT2-TX] TRANSMIT SKIPPED: m_iptt=" << m_iptt
                   << "m_iptt0=" << m_iptt0
                   << "m_transmitting=" << m_transmitting;
    }

    // TODO: stop
    if (!m_btxok && m_btxok0 && m_iptt == 1) {
        if (waveformTx()) {
            // FT2 is async — don't kill the waveform based on period math.
            // The Modulator will emit ft2WaveformDone() when the waveform
            // finishes playing, which triggers stopTx() cleanly.
            // Safety: force stop if waveform hasn't completed in 5 seconds.
            if (m_modulator->isFT2WaveformDone()) {
                qWarning() << "[FT2-TX] btxok edge: waveform already done,"
                            << "triggering stopTx()";
                stopTx();
            } else {
                qWarning() << "[FT2-TX] btxok edge: SKIPPED for FT2"
                            << "(waiting for waveform completion)";
            }
        } else {
            qWarning() << "[TX-CAUSE] stopTx: btxok falling edge"
                       << "(non-FT2) m_iptt=" << m_iptt;
            stopTx();
        }
    }

    // FT2: poll for waveform completion every guiUpdate tick.
    // The btxok edge check above is a one-shot — if the waveform wasn't
    // done at that instant, this continuous check catches it.
    //
    // [ARQ TX TIMING ASYNC-FINISH 2026-06-09]
    // Under arqFullRelax (defined ARQ_TX_ASYNC + active ARQ session +
    // Subspace mode), stopTx fires the instant `isFT2WaveformDone()`
    // returns true — WITHOUT waiting for `m_btxok` to flip false.
    //
    // m_btxok is derived from period-aligned `m_timeToSend`, so under
    // truly async TX (PTT-fire bypasses period at mainwindow.cpp:2770),
    // gating stopTx on `!m_btxok` reintroduces a period-aligned wait
    // at the END of every frame. That wait extends PTT-to-stopTx up
    // to a full period (~3.75 s) after Modulator finishes writing the
    // last waveform sample, which then trips the 5 s SAFETY force-stop
    // (see line ~3032 below). Net: a half-async design where TX-start
    // is async but TX-end is period-aligned. Frames extend past their
    // expected window, the next frame's PTT gets delayed, and the
    // receiver sees ill-timed or mid-period TX activity.
    //
    // This makes the async design symmetric: PTT-fire bypasses period
    // AND stopTx bypasses period when arqFullRelax is in effect. The
    // non-arqFullRelax branch (legacy synchronous modes, plain FT2 TX
    // outside ARQ) keeps its original `!m_btxok` gate exactly as
    // before.
    //
    // Conditional-compilation parity with the PTT-fire side: when
    // ARQ_TX_ASYNC is UNDEFINED (period-aligned test build), arqFullRelax
    // is forced false everywhere and this stopTx-side bypass also
    // becomes false. The two sides stay consistent — never one async
    // and the other not.
#ifdef ARQ_TX_ASYNC
    bool const arqFullRelaxStopTx = (m_nSubMode == Varicode::JS8CallFT2) &&
                                    m_chunkedArq && m_chunkedArq->hasActiveSession();
#else
    bool const arqFullRelaxStopTx = false;
#endif
#ifdef JS8_ENABLE_JTTY
    // [JTTY] m_btxok follows the period window; JTTY has no window.
    // Stop on waveform end, as an ARQ frame does.
    bool const jttyAsyncStop = (m_nSubMode == Varicode::JS8CallJTTY);
#else
    bool const jttyAsyncStop = false;
#endif
    // [ARQ TX TIMING ASYNC-FINISH RACE FIX 2026-06-10 (build 230)]
    // The original bypass `arqFullRelaxStopTx || !m_btxok` exposed a
    // race: at PTT-up, the Modulator's state is briefly still KeepAlive
    // (the transition to Synchronizing/Active happens inside the
    // queued Modulator::start() call). isFT2WaveformDone() returns
    // true under that state, so the poll fires stopTx 11 ms after
    // PTT-up — instant TX abort. The OLD `!m_btxok` gate accidentally
    // prevented this because m_btxok was just set true.
    //
    // Fix: under arqFullRelaxStopTx, additionally require that the
    // Modulator has actually started emitting waveform samples
    // (audioStartedMs() > 0). The Modulator sets that sentinel inside
    // readData() the moment it writes the first waveform sample. If
    // it's still -1, the waveform hasn't begun yet and isFT2WaveformDone
    // is reading the stale KeepAlive state.
    //
    // Non-arqFullRelax path is unchanged: legacy m_btxok gate applies.
    bool const audioActuallyStarted = m_modulator->audioStartedMs() > 0;
    bool const okToStopTx = (arqFullRelaxStopTx || jttyAsyncStop)
        ? (audioActuallyStarted && m_modulator->isFT2WaveformDone())
        : (!m_btxok && m_modulator->isFT2WaveformDone());
    if (waveformTx() && m_transmitting && m_iptt == 1
        && !m_tune
        && okToStopTx) {
        qCDebug(mainwindow_js8) << "[FT2-TX] waveform poll: done, triggering stopTx()"
                   << "arqFullRelaxStopTx=" << arqFullRelaxStopTx
                   << "audioActuallyStarted=" << audioActuallyStarted;
        stopTx();
    }

    // FT2 safety: force stop if TX has been running too long (stuck
    // Modulator). [BUILD 336 TODO #94] Cap scales with the waveform
    // actually playing (+3 s margin for period-boundary wait and
    // poll lag, floor 5 s) — the flat 5 s cap assumed single-frame
    // TX and would truncate the ~8.8 s Visible Hail composite.
    if (waveformTx() && m_transmitting && m_iptt == 1
        && !m_tune) {
        static qint64 ft2TxStartMs = 0;
        if (m_btxok && !m_btxok0) {
            ft2TxStartMs = DriftingDateTime::currentMSecsSinceEpoch();
        }
        if (ft2TxStartMs > 0) {
            qint64 elapsed = DriftingDateTime::currentMSecsSinceEpoch()
                             - ft2TxStartMs;
            qint64 const capMs =
                qMax(5000, m_modulator->ft2ExpectedDurationMs() + 3000);
            if (elapsed > capMs) {
                qWarning() << "[FT2-TX] SAFETY: TX exceeded" << capMs
                            << "ms cap, forcing stopTx() elapsed="
                            << elapsed << "ms";
                ft2TxStartMs = 0;
                stopTx();
            }
        }
    }
}

void UI_Constructor::updateClockUI(const QDateTime &now) {
    qint64 drift = DriftingDateTime::drift();
    QStringList parts;
    parts
        << (now.time().toString() +
            (!drift
                 ? " "
                 : QString(" (%1%2ms)").arg(drift > 0 ? "+" : "").arg(drift)));
    parts << now.date().toString("yyyy MMM dd");
    ui->labUTC->setText(parts.join("\n"));
}

// [study onelabel, operator 2026-11-20] The one place that decides the status
// bar's TX/RX label: called once per second (guiUpdate) and at every decode
// start (decodeBusy). decodeBusy used to write "Decoding" itself, over
// whatever the label said, so "TX waits for ...", "TX disabled by ..." and
// "Tx: ..." alternated with "Decoding" about twice a second (measured on the
// bench: two changes per second for the whole of a message's wait).
void UI_Constructor::updateTxStatusLabel() {
    if (m_transmitting) {
        tx_status_label.setStyleSheet(
            "QLabel{background-color: #ff2222; color:#000}");
        if (m_tune) {
            tx_status_label.setText("Tx: TUNE");
        } else {
            auto message =
                DecodedText(msgsent, msgibits, m_nSubMode).message();
            tx_status_label.setText(
                QString("Tx: %1").arg(message).left(40).trimmed());
        }
    } else if (m_monitoring) {
        if (m_tx_watchdog) {
            tx_status_label.setStyleSheet(
                "QLabel{background-color: #000; color:#fff}");
            tx_status_label.setText("Idle timeout");
        } else if (m_txDisabledRemote && !ui->monitorTxButton->isChecked()) {
            // [txquery, operator 2026-10-28] the station is off the
            // air on an outside program's order (phone, arbiter), not
            // the operator's; shown until TX enable changes again
            tx_status_label.setStyleSheet(
                "QLabel{background-color: #ffbf00; color:#000}");
            tx_status_label.setText(QStringLiteral("TX disabled by %1").arg(m_txHoldReason));
        } else if (m_askWaitingId != 0) {
            // [study askgrant] the message waits for the Arbiter's grant
            tx_status_label.setStyleSheet(
                "QLabel{background-color: #ffbf00; color:#000}");
            tx_status_label.setText(
                m_askWaitReason.isEmpty()
                    ? QStringLiteral("TX waits for the Arbiter")
                    : QStringLiteral("TX waits for %1").arg(m_askWaitReason));
        } else if (m_autoDisabledRemote && !ui->actionModeAutoreply->isChecked()) {
            // [autoset] the soft hold: no auto-replies on an outside
            // program's order, the operator may still send
            tx_status_label.setStyleSheet(
                "QLabel{background-color: #ffbf00; color:#000}");
            tx_status_label.setText(QStringLiteral("Autoreply disabled by %1").arg(m_autoHoldReason));
        } else {
            tx_status_label.setStyleSheet(
                "QLabel{background-color: #22ff22}");
            tx_status_label.setText(m_decoderBusy ? "Decoding"
                                                  : "Receiving");
        }
    } else if (!m_tx_watchdog) {
        tx_status_label.setStyleSheet("");
        tx_status_label.setText("");
    }
}

//------------------------------------------------------------- //guiUpdate()
void UI_Constructor::guiUpdate() {
    unsigned period = JS8::Submode::period(m_nSubMode);

    m_TRperiod = period; // Investigate: Does anyone need this?

    // Propagate any tx delay change to m_hb_loop and m_cq_loop.
    double tx_delay_now = m_config.txDelay();
    if (tx_delay_now != m_TxDelay) {
        m_TxDelay = tx_delay_now;
        qint64 tx_delay_ms = std::lround(tx_delay_now * 1000);
        m_hb_loop->onTxDelayChange(tx_delay_ms);
        m_cq_loop->onTxDelayChange(tx_delay_ms);
    }

    const QDateTime now = DriftingDateTime::currentDateTimeUtc();
    const qint64 seconds_since_epoch = now.toSecsSinceEpoch();

    if (m_transmitting or m_auto or m_tune) {
        refuseToSendIn30mWSPRBand();
        prepareSending(now.toMSecsSinceEpoch());
    } else if (m_nSubMode == Varicode::JS8CallFT2) {
        // DIAG BUILD 51: suppressed — fires every second (revert in Build 52)
#if 0
        static qint64 lastLogSec = 0;
        if (seconds_since_epoch != lastLogSec) {
            lastLogSec = seconds_since_epoch;
            qWarning() << "[FT2-TX] guiUpdate: NOT calling prepareSending"
                        << "transmitting=" << m_transmitting
                        << "auto=" << m_auto
                        << "tune=" << m_tune;
        }
#endif
    }

    // Once per second:
    if (seconds_since_epoch != m_sec0) {
        m_sec0 = seconds_since_epoch;

        updateClockUI(now);

        if (m_monitoring or m_transmitting) {
            // We are lucky that TX delay starts well into the second
            // and lasts less than a second. So as long as we
            // do this near the begining of a second, we will never hit
            // the confusing "progress" of tx delay.
            progressBar.setMaximum(period);
            int progress = seconds_since_epoch % period;
            progressBar.setValue(progress);
        } else {
            progressBar.setValue(0);
        }

        updateTxStatusLabel();
        if (m_transmitting) {
            transmitDisplay(true);
        } else if (m_monitoring) {
            transmitDisplay(false);
        }

        auto callLabel = m_config.my_callsign();
        if (m_config.use_dynamic_grid() && !m_config.my_grid().isEmpty()) {
            callLabel =
                QString("%1 - %2").arg(callLabel).arg(m_config.my_grid());
        }
        ui->labCallsign->setText(callLabel);

        if (!m_monitoring) {
            ui->signal_meter_widget->setValue(0, 0);
        }

        // once per period
        if (seconds_since_epoch % period == 0) {
            tryBandHop();
        }

        // Need to do processing at the end of the period
        // or when there is something in m_rxActivityQueue.
        bool forceDirty = (seconds_since_epoch % period == 0) ||
                          ((seconds_since_epoch - 1) % period == 0) ||
                          !m_rxActivityQueue.isEmpty();

        // update the dial frequency once per second..
        displayDialFrequency();
        updateHBButtonDisplay();
        updateCQButtonDisplay();
#ifdef JS8_ENABLE_FT2
        // [ssdetect borrow] return borrowed Subspace decode when the
        // ARQ session predicate goes false -- ANY ending (complete,
        // cancel, halt, timeout) restores identically.
        serviceSubspaceDecodeBorrow();
#endif

        // once per second...but not when we're transmitting, unless it's in the
        // first second...
        if (!m_transmitting || (seconds_since_epoch % period == 0)) {
            // process all received activity...
            processActivity(forceDirty);

            // process outgoing tx queue...
            processTxQueue();

            // once processed, lets update the display...
            // [#298] no longer FORCED on the period boundary: the band
            // activity rebuilds when its content changed (measured in
            // displayActivity); the per-second age pass below keeps
            // the Age cells moving without a rebuild.
            displayActivity(false);
            updateButtonDisplay();
            updateTextDisplay();
        }

        // Refresh the callsign list (right pane) every second regardless
        // of forceDirty / transmit state. displayActivity's forceDirty
        // gate was starving the right pane of redraws — Age/SNR stayed
        // frozen between decodes and during our own TX even though
        // m_callActivity was being updated per-frame. The left pane
        // (band activity) stays on the gated displayActivity path since
        // it's heavier and doesn't need a per-second tick.
        //
        // Build 121: split the refresh into a cheap Age-only tick and a
        // full rebuild. logCallActivity bumps m_callActivityVersion on
        // insert/update; if nothing has changed since the last full
        // render we just walk existing rows and rewrite the Age cell
        // (O(V) setText calls, no sort, no allocations). Any model
        // change falls back to a full displayCallActivity rebuild,
        // which syncs m_callActivityRenderedVersion at the end.
        // Windows users were seeing 4-40% CPU from the unconditional
        // once-per-second rebuild — especially with large callsign
        // lists, where Qt's QTableWidget mutations are meaningfully
        // heavier than on Linux (GDI font metrics, UIA accessibility
        // events, per-insert widget-style polish).
        if (m_callActivityVersion != m_callActivityRenderedVersion) {
            displayCallActivity();
        } else {
            refreshCallActivityAgeOnly();
        }
#ifdef JS8_ENABLE_JTTY
        // [audit M3] a frequency-driven speed switch that was refused
        // while transmitting is retried the moment it is allowed
        if (m_jttyTransitionPending && canChangeSpeedNow())
            applyJttyModeTransition();
#endif
        // [#298] the band activity's own age-only tick: rewrites the
        // Age cells of the rows that exist, and asks displayActivity
        // for a rebuild only when a row aged out or a directed tint
        // expired. Rows keep their identity under a double-click.
        refreshBandActivityAgeOnly();
    } // end of stuff we do once per second.

    displayTransmit();

    m_iptt0 = m_iptt;
    m_btxok0 = m_btxok;

    // Set the time to hit the start of the next UI_POLL_INTERVAL_MS slot.
    // This automatically hits close to the start of each second
    // Update mode button enable state (disable during TX)
    {
        // arqBusy treats an in-flight chunked super-message as one
        // continuous TX for UI purposes. Between chunks m_transmitting
        // drops momentarily — without the arqBusy gate, buttons would
        // flicker enabled→disabled with each chunk. Holding them
        // disabled for the entire session prevents the operator from
        // changing mode / toggling ARQ / typing into the outgoing box
        // mid-protocol. Cleared by sendComplete / sendFailed /
        // messageDelivered / halt.
        // [RX-SIDE NO-LOCK 2026-06-10] hasActiveTxSession() —
        // fires only when WE are sending. Receiver-side buttons
        // stay usable mid-RX.
        // [BUILD 341 capLock] The capability-negotiation window (a
        // transfer parked on QUERY ARQ?, m_pendingFilePath /
        // m_pendingLinkUrl set) is part of the SAME session for UI
        // purposes: the box and mode must stay locked from the
        // operator's send click straight through negotiation into
        // the chunked TX — not unlock for the 20-130 s gap in the
        // middle. Cleared by capability capture (resumes into the
        // session lock), timeout fallback (ditto), or abort.
        // [BUILD 343.3 rxLock] Operator decision 2026-07-20 revising
        // the RX-SIDE NO-LOCK call of 2026-06-10: with V3 the
        // receiver is an active protocol participant (ACK keyups
        // every chunk), so speed/mode/macros/send lock during an
        // active native RECEIVE too. The outgoing text box stays
        // EDITABLE on the RX side (compose while receiving — "TYPE
        // AN OUTGOING MESSAGE HERE, WAIT TO SEND"); only the box's
        // TX-side lock keys on arqBusy below.
        bool const arqRxBusy =
            m_chunkedArq && m_chunkedArq->hasActiveRxWindow();
        // [2026-07-23 negophase] The "|| m_pending*" hand-copy that
        // used to be spliced in here is GONE: hasActiveTxSession() now
        // reports the negotiation phase itself, so this reads the same
        // way every other consumer does.
        bool const arqBusy =
            (m_chunkedArq && m_chunkedArq->hasActiveTxSession()) ||
            arqRxBusy ||
            m_autoRouteActive; // [autoroute] locks as ARQ mode does
        // [hbrelay TODO #191] TX-side flag follows the config every
        // tick -- cheap, never stale; the packer asserts the
        // historical "HB RELAY" subtype only while relaying is on.
        Varicode::setHbRelayFlag(!m_config.relay_off());
        // Two-tier gate (2026-06-08, follow-up):
        //   canChangeSpeed — speed mode buttons (S/N/F/T/⚡). Re-
        //     enabled BETWEEN chunks during an ARQ session so the
        //     operator can adapt to changing band conditions mid-
        //     super-message (genuinely useful — drop to Slow if SNR
        //     tanks, bump to Turbo if it's clean).
        //   canChangeMode — ARQ button + menu action. Stays locked
        //     for the full session: flipping ARQ mid-protocol would
        //     yank the state machine out from under itself, which
        //     IS unsafe.
        // [BUILD 342.22 v3SpeedLock] See the menu-action site: V3
        // native sessions lock speed for the whole session.
        // [BUILD 343.3 rxLock] And the RX side of one (arqRxBusy).
        // [TODO #112] Single definition — see canChangeSpeedNow().
        bool const canChangeSpeed = canChangeSpeedNow();
        bool const canChangeMode = canChangeSpeed && !arqBusy;
        // [JTTY, operator 2026-10-12] in JTTY MODE every speed button
        // is disabled (the Mode menu is the way back to JS8 mode)
        bool const speedFree = canChangeSpeed && !jttyMode();
        if (ui->modeBtnNormal && ui->modeBtnNormal->isEnabled() != speedFree) ui->modeBtnNormal->setEnabled(speedFree);
        if (ui->modeBtnFast && ui->modeBtnFast->isEnabled() != speedFree) ui->modeBtnFast->setEnabled(speedFree);
        if (ui->modeBtnTurbo && ui->modeBtnTurbo->isEnabled() != speedFree) ui->modeBtnTurbo->setEnabled(speedFree);
        if (ui->modeBtnSlow && ui->modeBtnSlow->isEnabled() != speedFree) ui->modeBtnSlow->setEnabled(speedFree);
        if (ui->modeBtnFT2 && ui->modeBtnFT2->isEnabled() != speedFree) ui->modeBtnFT2->setEnabled(speedFree);
#ifdef JS8_ENABLE_JTTY
        if (ui->modeBtnJTTY && ui->modeBtnJTTY->isEnabled() != speedFree) ui->modeBtnJTTY->setEnabled(speedFree);
#endif

        // [BUILD 298] m_arqButton enable gate REMOVED — button deleted.
        // The canChangeMode rule still applies to the underlying
        // QAction (which governs the ChunkedArq::Manager and
        // Modulator state), so Subspace mode-switch interlock
        // continues to work for the "Send using ARQ" menu action.
        if (ui->actionModeReplicatorProtocol &&
            ui->actionModeReplicatorProtocol->isEnabled() != canChangeMode) {
            ui->actionModeReplicatorProtocol->setEnabled(canChangeMode);
        }
        // Control menu items locked for the full ARQ session too —
        // operator can't fire a HAIL / CQ broadcast through the menu
        // mid-protocol. Natural state for actionHeartbeat is
        // m_hbModeAvailable (set by setHeartbeatEnabled). Natural for
        // actionCQ is always enabled. AND with !arqBusy to add the
        // session-lock without losing the underlying gating.
        if (ui->actionHeartbeat) {
            bool const wantHb = m_hbModeAvailable && !arqBusy;
            if (ui->actionHeartbeat->isEnabled() != wantHb) {
                ui->actionHeartbeat->setEnabled(wantHb);
            }
        }
        if (ui->actionCQ) {
            bool const wantCq = !arqBusy;
            if (ui->actionCQ->isEnabled() != wantCq) {
                ui->actionCQ->setEnabled(wantCq);
            }
        }

        // Outgoing-text widget mirrors the same lock: read-only +
        // "transmitting" visual property for the duration of the ARQ
        // session, so the operator can't edit between chunks (the
        // protocol layer is filling it with chunk bodies). The
        // existing per-frame readOnly toggling at prepareNextMessageFrame
        // already handles single-frame TX; this extends to span
        // chunk-to-chunk gaps inside an ARQ super-message.
        // [BUILD 343.3 rxLock] Box lock is TX-side ONLY (session or
        // parked negotiation) — the RX-side lock (arqRxBusy) gates
        // buttons/menus above but leaves the box editable so the
        // operator can compose while receiving.
        // [2026-07-23 negophase] Second hand-copy deleted — same
        // reason as the one in guiUpdate's arqBusy.
        bool const arqBoxBusy =
            (m_chunkedArq && m_chunkedArq->hasActiveTxSession()) ||
            m_autoRouteActive; // [autoroute] box locked, banner shows
        if (ui->extFreeTextMsgEdit) {
            if (arqBoxBusy && !ui->extFreeTextMsgEdit->isReadOnly()) {
                ui->extFreeTextMsgEdit->setReadOnly(true);
                update_dynamic_property(ui->extFreeTextMsgEdit,
                                        "transmitting", true);
                // [BUILD 341 arqPrompt] Banner while the box is
                // locked for the ARQ operation (session or parked
                // negotiation).
                m_arqBoxLocked = true;
                refreshOutgoingPlaceholder();
            } else if (!arqBoxBusy && !m_transmitting &&
                       (ui->extFreeTextMsgEdit->isReadOnly() ||
                        m_arqBoxLocked) &&
                       m_txFrameQueue.isEmpty()) {
                // Only clear when BOTH ARQ session is over AND no
                // normal TX is in flight. Don't fight the per-frame
                // readOnly toggling that startTxNonArq / prepareNextMessageFrame
                // own for plain TXes.
                // [BUILD 341 arqPrompt] m_arqBoxLocked in the
                // condition: stopTx's drain path clears readOnly
                // itself, which would skip this branch and leave the
                // MULTI-PART banner stuck.
                ui->extFreeTextMsgEdit->setReadOnly(false);
                update_dynamic_property(ui->extFreeTextMsgEdit,
                                        "transmitting", false);
                m_arqBoxLocked = false;
                refreshOutgoingPlaceholder();
            }
        }
    }

    // and hence close to the start of each transmit period.
    qint64 now_at_end_ms = DriftingDateTime::currentMSecsSinceEpoch();
    qint64 time_into_poll_slot = now_at_end_ms % UI_POLL_INTERVAL_MS;
    qint64 until_start_of_next_poll_slot =
        UI_POLL_INTERVAL_MS - time_into_poll_slot;

    m_guiTimer.start(until_start_of_next_poll_slot);
} // End of guiUpdate

void UI_Constructor::startTx() {
#if IDLE_BLOCKS_TX
    if (m_tx_watchdog) {
        return;
    }
#endif

    auto text = ui->extFreeTextMsgEdit->toPlainText();

#ifdef JS8_ENABLE_JTTY
    // [JTTY] In JTTY mode the text goes out as JTTY messages through
    // the plain path: the ARQ intercept below is never reached, so only
    // legible text can leave on JTTY (ARQ has no JTTY transport).
    if (m_nSubMode == Varicode::JS8CallJTTY) {
        if (m_chunkedArq && m_chunkedArq->arqInProgress())
            qCWarning(mainwindow_js8)
                << "[JTTY-TX] ARQ switch is on but has no JTTY transport;"
                   " sending plain text";
        startTxNonArq();
        return;
    }
#endif

    // [QUEUE PROVENANCE 2026-06-10 build 247]
    // If the current edit-box content matches the most recent text
    // queued in by processTxQueue (autoreply, relay forward, TCP API
    // send), the operator is just clicking Send on a system-built
    // reply — NOT typing a fresh ARQ candidate. Route directly to
    // startTxNonArq so the ARQ gate doesn't get a chance to mis-classify
    // a relay-marker reply path ("K9AVT>WM8Q STATUS …") as an explicit
    // ARQ-relay request and wrap it. Mirrors the Build 205 design:
    // ARQ wrapping is reserved for content the operator typed directly.
    if (!m_lastQueueInjectedText.isEmpty() &&
        text == m_lastQueueInjectedText) {
        qWarning() << "[ARQ] startTx: queue-injected text detected"
                   << "→ routing to startTxNonArq (no ARQ wrap)"
                   << "textHead=" << text.left(40);
        m_lastQueueInjectedText.clear();
        startTxNonArq();
        return;
    }

    // ARQ intercept: when ARQ is enabled AND the
    // operator has selected a target callsign, hand the FULL outgoing
    // text to ChunkedArq::Manager::sendChunked instead of the normal
    // TX queue. The Manager splits, tags (#NN.CC/TT.HHHH), and feeds
    // chunked sub-frames back through wantToTransmit →
    // onChunkedWantToTransmit one at a time. Each sub-frame is what
    // the operator sees in the edit widget while it's TXing. Falls
    // through to normal TX if the peer / toggle gates don't line up.
    //
    // Mode-agnostic: ARQ runs in ANY submode (Normal, Fast, Turbo,
    // Slow, Subspace). In Subspace (FT2) the prepareSending +
    // Modulator FT2 bypass paths give async cycle-independent TX; in
    // synchronous modes (Normal/Fast/Turbo/Slow) ARQ falls back to
    // period-aligned cadence — slower per-chunk wall clock, but the
    // protocol is identical and ACK/NACK semantics work the same.
    // Resolve the ARQ peer via THE shared rule
    // (ChunkedArq::effectivePeer, same function the enable gate and
    // the file/link resolver use): selected INDIVIDUAL callsign wins;
    // an empty, @group, or non-callsign selection defers to the
    // text's own leading-callsign addressee; empty when neither
    // yields a single ACKable station (group sends fall through to
    // normal directed TX). [BUILD 341 sendPeer] This used to be a
    // hand-rolled copy that only fell back on an EMPTY selection —
    // so "WM8Q/P MSG …" with @ALLCALL selected passed the enable
    // gate but resolved @ALLCALL here and silently shipped non-ARQ.
    QString const arqPeer =
        ChunkedArq::effectivePeer(callsignSelected(), text);
    bool const arqHasMgr    = (m_chunkedArq != nullptr);
    bool const arqEnabled   = arqHasMgr && m_chunkedArq->arqInProgress();
    // effectivePeer returns a validated individual callsign or empty
    // — free-text like "TESTING MY RIG" yields empty (no ACKable
    // destination), @groups are never returned.
    bool const arqHasPeer   = !arqPeer.isEmpty();
    bool const arqHasText   = !text.trimmed().isEmpty();

    // Directed-command detection. Structured single-frame JS8 queries
    // and commands (SNR?, INFO?, STATUS?, MSG, MSG TO:, ACK, NACK,
    // AGN?, GRID?, HEARING?, QUERY ..., etc.) MUST go on-air as their
    // native directed-message form, not ARQ-wrapped. Wrapping them
    // would embed the command inside a chunked-DATA payload with the
    // #NN.CC/TT.HHHH marker — the recipient's directed-cmd parser
    // wouldn't recognize it, so the autoreply (SNR reply, INFO reply,
    // etc.) would never fire and the operator's query would silently
    // succeed in delivery but fail in purpose. Per Andy 2026-06-08:
    // source can be user-typed, pasted, or recalled saved message.
    //
    // Detection uses Varicode::packDirectedMessage on the line minus
    // the optional "<mycall>: " self-prefix (JS8 typeahead form).
    // The packer returns non-empty ONLY when the line parses as a
    // valid directed message with a known command AND a valid
    // callsign in the TO field — false positives are essentially
    // impossible on free-text bodies that just happen to start with
    // a callsign-like token (the cmd_pattern requires a recognized
    // keyword from directed_cmds).
    bool arqBodyIsDirectedCmd = false;
    {
        QString const myCallUp = m_config.my_callsign().trimmed().toUpper();
        QString probe = text.trimmed();
        if (!myCallUp.isEmpty() &&
            probe.toUpper().startsWith(myCallUp + ":")) {
            probe = probe.mid(myCallUp.length() + 1).trimmed();
        }
        QString dirTo, dirCmd, dirNum;
        bool dirToCompound = false;
        int dirN = 0;
        QString dirFrame = Varicode::packDirectedMessage(
            probe, myCallUp, &dirTo, &dirToCompound, &dirCmd, &dirNum,
            &dirN);
        // If the bare text doesn't pack (no leading callsign), try
        // again with the selected peer prepended — mirrors JS8's own
        // AUTO_PREPEND_DIRECTED logic in Varicode.cpp:2114. This
        // catches the case where the operator clicks the STATUS /
        // INFO / TYPING (or any other directed-cmd) macro while a
        // peer is selected: the macro writes "STATUS …" alone into
        // the widget, JS8 will auto-prepend the peer at TX time to
        // form "K9AVT STATUS …" — which IS a directed message that
        // must not get ARQ-wrapped. Without this second try the ARQ
        // gate would see the bare "STATUS …" as un-packable, the
        // selected peer as valid, and (wrongly) wrap the whole macro
        // output as a chunked super-message (operator observed
        // 2026-06-08).
        QString triedProbeWithPeer;
        if (dirFrame.isEmpty() && !arqPeer.isEmpty() &&
            !arqPeer.startsWith('@') &&
            Radio::is_callsign(arqPeer)) {
            triedProbeWithPeer = arqPeer + QStringLiteral(" ") + probe;
            dirFrame = Varicode::packDirectedMessage(
                triedProbeWithPeer, myCallUp, &dirTo, &dirToCompound,
                &dirCmd, &dirNum, &dirN);
        }
        // packDirectedMessage returns non-empty for ANY line that
        // parses as a directed frame — INCLUDING the slot-31 "send
        // freetext" marker (literal " " or "  "). That marker is
        // exactly the case ARQ exists to handle: long free-text to a
        // specific peer. Treating it as "directed cmd, skip ARQ"
        // (Build 208 bug, exposed at full strength by Build 215's
        // peer-prepend retry) made every "K9AVT <anything>" body
        // bypass ARQ wrapping and ship as plain freetext. Now: skip
        // ARQ only when the matched cmd is a structured query/
        // command (SNR?, INFO?, STATUS?, MSG, ACK, NACK, AGN?, GRID?,
        // HEARING?, QUERY..., etc. — anything BUT the freetext
        // marker).
        QString const cmdTrimmed = dirCmd.trimmed();
        bool const isFreetextCmd = cmdTrimmed.isEmpty();
        // [MSG-VIA-ARQ 2026-06-10 build 241]
        // MSG and MSG TO: must NOT short-circuit ARQ — they're
        // exactly what ARQ exists to wrap. ChunkedArq.cpp:286-304
        // already detects MSG / MSG TO: bodies on sendChunked() and
        // sets `wasMsgCmd = true` so the assembled body gets routed
        // to the receiver's inbox on sendComplete. Letting the gate
        // flag MSG as "directed cmd → skip ARQ" defeats that path:
        // the MSG goes out as plain freetext, never gets chunked,
        // never gets reliable delivery, and the receiver never
        // deposits it in their inbox. Treat MSG / MSG TO: as
        // ARQ-bound regardless of the directed-cmd match.
        bool const isMsgCmd =
            (cmdTrimmed.compare(QStringLiteral("MSG"),
                                Qt::CaseInsensitive) == 0) ||
            (cmdTrimmed.compare(QStringLiteral("MSG TO:"),
                                Qt::CaseInsensitive) == 0);
        // [RELAY-VIA-ARQ 2026-06-10 build 243]
        // Relay cmd ">" gets the same exemption as MSG: ARQ wraps the
        // super-message and the receiver-side hook injects into
        // m_messageBuffer so the existing ">" handler at
        // processCommandActivity.cpp:561 fires and forwards verbatim.
        bool const isRelayCmd =
            (cmdTrimmed == QStringLiteral(">"));
        arqBodyIsDirectedCmd =
            !dirFrame.isEmpty() && !isFreetextCmd &&
            !isMsgCmd && !isRelayCmd;

        // JS8-specific macros not in directed_cmds. TYPING is the
        // typing-indicator emitted by the TYPING... button — it has
        // no directed_cmds entry so packDirectedMessage can't match
        // it even with peer prepended, but it must not get ARQ-
        // wrapped (Subspace-only, must go on-air as the raw "TYPING..."
        // pattern the peer recognizes).
        if (!arqBodyIsDirectedCmd) {
            QString const upperProbe = probe.toUpper();
            QString bodyAfterPeer = upperProbe;
            if (!arqPeer.isEmpty()) {
                QString const peerPrefix = arqPeer.toUpper() + QStringLiteral(" ");
                if (upperProbe.startsWith(peerPrefix)) {
                    bodyAfterPeer = upperProbe.mid(peerPrefix.length()).trimmed();
                }
            }
            if (bodyAfterPeer.startsWith(QStringLiteral("TYPING"))) {
                arqBodyIsDirectedCmd = true;
            }
        }
    }

    bool const arqGateOpen  = arqEnabled && arqHasPeer && arqHasText &&
                              !arqBodyIsDirectedCmd;
    // [GATE-LOG-VERBOSE 2026-06-10 build 240]
    // Operator reported regular free text being misclassified as a
    // directed cmd → ARQ skipped → TX goes as plain freetext when
    // it should be ARQ-wrapped. The gate log alone doesn't show
    // which packer matched the text or what cmd was extracted, so
    // include the text body and parsed cmd here.
    qWarning() << "[ARQ] startTx gate:"
               << "hasMgr=" << arqHasMgr
               << "enabled=" << arqEnabled
               << "peer=" << arqPeer
               << "validPeer=" << arqHasPeer
               << "hasText=" << arqHasText
               << "isDirectedCmd=" << arqBodyIsDirectedCmd
               << "textLen=" << text.length()
               << "textHead=" << text.left(40)
               << "→ arqGateOpen=" << arqGateOpen;
    if (arqGateOpen) {
        // Strip both forms of leading addressing from the body before
        // handing to ChunkedArq. encodeChunkedData re-prepends
        // "<myCall>: <peer> " so without stripping the wire would
        // double-prefix (the symptom flagged in todo #38). Two layers:
        //   1. Optional "<myCall>:" self-prefix (JS8 typeahead form)
        //   2. Optional leading "<peer> " token
        QString arqBody = text.trimmed();
        QString const myCallUp = m_config.my_callsign().trimmed().toUpper();
        if (!myCallUp.isEmpty() &&
            arqBody.toUpper().startsWith(myCallUp + ":")) {
            arqBody = arqBody.mid(myCallUp.length() + 1).trimmed();
        }
        QString const peerPrefix = arqPeer.toUpper() + " ";
        if (arqBody.toUpper().startsWith(peerPrefix)) {
            arqBody = arqBody.mid(peerPrefix.length()).trimmed();
        }
        // [RELAY-VIA-ARQ checksum compute 2026-06-10 build 243]
        // For checksumed buffered cmds (currently: relay ">"), compute
        // the 16-bit checksum the on-air pipeline would have added and
        // bake it into the body BEFORE chunking. The receiver-side hook
        // (chunkedArqHooks::onChunkedRelayMessageReceived) populates
        // m_messageBuffer; processBufferedActivity then validates the
        // checksum just like a regular on-air cmd. No layer punch-
        // through, no special-case RX checksum-skip — the wire body
        // looks exactly like the freetext-continuation an on-air sender
        // would have produced. Same pattern (checksum16, space-prefix,
        // 3-char hex) as Varicode.cpp:2408 packMessage path.
        // [RELAY REGEX 2026-06-10 build 245] Accept both "<call>> body"
        // and "<call>>body" forms — the on-air ">" cmd's callsign
        // pattern uses type=[> ] where the type is part of the
        // callsign capture, so no space between ">" and the rest is a
        // valid wire form. Without this fix the no-space form skipped
        // the checksum and the receiver couldn't validate.
        static QRegularExpression const relayBodyRe(
            QStringLiteral(R"(^\s*[A-Z0-9/]+>\s*(?<inner>\S.*)$)"),
            QRegularExpression::CaseInsensitiveOption);
        if (auto const m = relayBodyRe.match(arqBody); m.hasMatch()) {
            QString const inner = m.captured("inner").trimmed();
            QString const crc   = Varicode::checksum16(inner);
            arqBody = QString("%1 %2").arg(arqBody.trimmed(), crc);
            qWarning() << "[ARQ] relay-cmd: checksum16 appended"
                       << "inner=" << inner << "crc=" << crc;
        }
        qWarning() << "[ARQ] startTx: routing through ChunkedArq"
                   << "peer=" << arqPeer
                   << "bodyChars=" << arqBody.size()
                   << "(was" << text.size() << "incl prefix)";
        auto const result =
            m_chunkedArq->sendChunked(arqPeer, arqBody, m_nSubMode);
        if (result.ok) {
            // [TODO #143 fullrestore] "Restore Previous Message" must
            // return the operator's ENTIRE original message, pristine.
            // Store it here at dispatch; the per-frame bookkeeping at
            // prepareNextMessageFrame is suppressed while the chunked
            // send is active (hasActiveTxSession) so per-sub-msg wire
            // text (addressing + #NN.CC/TT.HHHH markers) never
            // overwrites it. Field incident 2026-08-06 (WD4KAV): the
            // restore buffer held only the LAST sub-msg's wire text,
            // marker included.
            m_lastTxMessage = arqBody;
        }
        if (!result.ok) {
            qWarning() << "[ARQ] sendChunked rejected:" << result.error;
            // 2026-06-07 operator request: when the super-message is
            // rejected as too long for ARQ, CANCEL the TX entirely
            // rather than falling through to plain (non-ARQ) directed
            // send. Same treatment for "too_long" and any other hard-
            // failure reason — the failure dialog already pops via
            // onChunkedSendFailed (connected to sendFailed signal), so
            // the operator sees the message; we just don't ALSO send
            // the body as a non-chunked directed blast.
            //
            // "busy" is the one fall-through-worthy case: the operator
            // hit Send while a prior ARQ session was still in flight.
            // For now we treat it identically (cancel). If a future use
            // case wants busy → plain-TX fallthrough, branch on result.
            // error here.
            //
            // [TODO #90 2026-07-14] Two fixes on this branch:
            // (a) do NOT clear the outgoing box — sendRestoreRequested
            //     (direct connection) has ALREADY restored the
            //     operator's text inside the sendChunked() call above;
            //     the old clear() here wiped that restore (defeating
            //     TODO #51) and made the text silently vanish.
            // (b) reset the Send button state. The early return left
            //     startTxButton CHECKED, so the operator's next click
            //     couldn't re-fire toggled(true) — Send appeared dead
            //     until a mode switch. Blocker prevents the
            //     toggled(false) → resetMessage → haltAll chain.
            {
                QSignalBlocker const block(ui->startTxButton);
                ui->startTxButton->setChecked(false);
            }
            return;
        } else {
            // sendChunked already emitted wantToTransmit for chunk 1,
            // which the onChunkedWantToTransmit slot pre-filled into
            // extFreeTextMsgEdit + enqueued. Leave startTxButton
            // CHECKED — same as normal multi-frame TX. Toggling it
            // off here would re-trigger on_startTxButton_toggled(false)
            // → resetMessage → on_stopTxButton_clicked → haltAll(),
            // killing the ARQ session we just started.
            return;
        }
    }

    // ARQ gate fell through. Dispatch to the shared non-ARQ TX entry,
    // which is also what processTxQueue calls for auto-replies / bot
    // traffic — single chokepoint for the plain TX path.
    startTxNonArq();
}

// Non-ARQ TX entry. Used by:
//   - startTx (when the operator clicks Send and the ARQ gate is closed)
//   - processTxQueue (auto-replies, HB/CQ loop traffic, TCP API sends,
//     relay messages — anything that didn't originate from the operator
//     directly typing into extFreeTextMsgEdit and hitting Send)
//
// This function MUST NOT consult the ARQ gate. The whole point of
// having it separate from startTx is that the auto-reply / queue
// drain path can reach TX without any risk of accidentally wrapping
// a system-built reply in chunked-ARQ wire format. See ARQ provenance
// design note (todo #46, locked 2026-06-08): "ARQ wrapping is a thing
// that can only happen on the Send-button path, by construction."
void UI_Constructor::startTxNonArq() {
#if IDLE_BLOCKS_TX
    if (m_tx_watchdog) {
        return;
    }
#endif

    auto text = ui->extFreeTextMsgEdit->toPlainText();

    if (!ensureCreateMessageReady(text)) {
        return;
    }

    if (!prepareNextMessageFrame()) {
        return;
    }

    m_dateTimeQSOOn = QDateTime{};
    if (m_transmitting)
        m_restart = true;

    if (!m_auto)
        auto_tx_mode(true);

    // disallow editing of the text while transmitting
    // ui->extFreeTextMsgEdit->setReadOnly(true);
    update_dynamic_property(ui->extFreeTextMsgEdit, "transmitting", true);

    // update the tx button display
    updateTxButtonDisplay();
}

void UI_Constructor::transmit() {
    // Guard: don't restart audio if Modulator is already playing.
    // Double-transmit causes stop/restart which triggers USB codec sleep/wake
    // on devices like the IC-7300, producing a ~2 second audio gap.
    if (!m_modulator->isIdle()) {
        qWarning() << "[FT2-TX] transmit(): SKIPPED — Modulator already active"
                    << "freq=" << (freq() + m_XIT) << "submode=" << m_nSubMode
                    << "m_transmitting=" << m_transmitting
                    << "genAudio=" << m_generateAudioWhenPttConfirmedByTX
                    << "m_iptt=" << m_iptt << "m_iptt0=" << m_iptt0;
        return;
    }
    qWarning() << "[FT2-TX] transmit(): emitting sendMessage"
                << "freq=" << (freq() + m_XIT) << "submode=" << m_nSubMode
                << "modIdle=" << m_modulator->isIdle()
                << "m_transmitting=" << m_transmitting
                << "genAudio=" << m_generateAudioWhenPttConfirmedByTX
                << "m_iptt=" << m_iptt << "m_iptt0=" << m_iptt0;
    // [BUILD 328] Pre-roll preamble classifier removed — pivoted to
    // full-frame bolt (see on_sendBoltAction_triggered). The bolt
    // mode-flag on Modulator is now set ONLY by the explicit beacon
    // action, not by every TX. Cleared here defensively in case a
    // previous beacon's flag survived.
    if (m_modulator) {
        m_modulator->setPaintBoltPreamble(false);
    }

    Q_EMIT sendMessage(freq() + m_XIT, m_nSubMode, m_TxDelay, m_soundOutput,
                       m_config.audio_output_channel());
    ui->signal_meter_widget->setValue(0, 0);
}

void UI_Constructor::stopTx() {
    // [TX-CADENCE 2026-06-09] capture timestamp on every stopTx so
    // we can correlate with the next PTT-up's msSinceLastTx to find
    // where the 1.4 s slack lives in the
    // stopTx → prepareNextMessageFrame → next-PTT chain. Observed
    // single chunk where PTT #3 was 5189 ms after PTT #2 instead of
    // the steady-state 3790 ms — RX missed exactly one decode.
    qint64 const nowMsCadence = QDateTime::currentMSecsSinceEpoch();
    qint64 const msSincePtt = m_lastTxStartTime.isValid()
        ? m_lastTxStartTime.msecsTo(DriftingDateTime::currentDateTimeUtc())
        : qint64{-1};
    qWarning() << "[TX-CADENCE] stopTx entered: msSincePtt=" << msSincePtt
               << "nowMs=" << nowMsCadence;
    qWarning() << "[FT2-TX] stopTx(): m_iptt=" << m_iptt
                << "m_iptt0=" << m_iptt0
                << "m_transmitting=" << m_transmitting
                << "submode=" << m_nSubMode
                << "m_TRperiod=" << m_TRperiod;

    // [AUDIO-CADENCE PROBE 2026-06-09] Read the timestamps captured
    // inside Modulator::readData() for this cycle. Hand-back tells us
    // when the Modulator wrote the first/last waveform sample into the
    // audio device's buffer. msSincePttToAudioStart = how long after
    // PTT the Modulator actually began emitting waveform samples (vs
    // silence). msAudioDuration = how long it took to emit the whole
    // waveform on the Modulator side (should be ~2520ms if not gated
    // by buffer back-pressure from the audio device).
    if (m_modulator && m_nSubMode == Varicode::JS8CallFT2) {
        qint64 const ttsPtt = m_lastTxStartTime.isValid()
            ? m_lastTxStartTime.toMSecsSinceEpoch()
            : qint64{-1};
        qint64 const tAudioStart = m_modulator->audioStartedMs();
        qint64 const tAudioEnd = m_modulator->audioEndedMs();
        qint64 const msPttToAudioStart =
            (ttsPtt > 0 && tAudioStart > 0) ? (tAudioStart - ttsPtt) : -1;
        qint64 const msAudioDuration =
            (tAudioStart > 0 && tAudioEnd > 0) ? (tAudioEnd - tAudioStart) : -1;
        qint64 const msAudioEndToStopTx =
            (tAudioEnd > 0) ? (nowMsCadence - tAudioEnd) : -1;
        qCDebug(mainwindow_js8) << "[AUDIO-CADENCE] tPtt=" << ttsPtt
                   << "tAudioStart=" << tAudioStart
                   << "tAudioEnd=" << tAudioEnd
                   << "msPttToAudioStart=" << msPttToAudioStart
                   << "msAudioDuration=" << msAudioDuration
                   << "msAudioEndToStopTx=" << msAudioEndToStopTx;
    }

    auto dt = DecodedText(m_currentMessage.trimmed(), m_currentMessageBits,
                          m_nSubMode);
#ifdef JS8_ENABLE_JTTY
    // [JTTY] the message is plain text, never a JS8 frame to unpack
    QString const lastTxText = m_nSubMode == Varicode::JS8CallJTTY
                                   ? m_currentMessage.trimmed()
                                   : dt.message();
#else
    QString const lastTxText = dt.message();
#endif
    // [STATUS-BAR ARQ PROGRESS 2026-06-11 build 253]
    // When an ARQ session is active, last_tx_label is owned by the
    // ARQ progress override ("ARQ: #x/y (z repeats)"). Suppressing the
    // per-frame "Last Tx: <message>" update keeps the progress visible
    // through the cycle gap until the next chunk's progressUpdate
    // refreshes it (or progressEnd restores the pre-ARQ cache). Without
    // this, every chunk-done event would briefly overwrite the
    // progress with "Last Tx: <chunk text>" for ~3.75s before the next
    // progressUpdate clobbered it back.
    if (!m_lastTxLabelCacheValid) {
        last_tx_label.setText("Last Tx: " + lastTxText);
    }

    Q_EMIT endTransmitMessage();

    m_btxok = false;
    m_transmitting = false;
    m_iptt = 0;
    // [BUILD 356 ringpurge, field 2026-08-03] Watermark: everything
    // in the L2 ring older than this instant is own-TX-era audio —
    // half-duplex, so it is physically meaningless (leakage/garbage
    // at our own offset) yet it stayed in the 7.5 s decode window
    // and wrecked the noise-baseline estimate for ~7.5 s after every
    // unkey. Auto-ACKs arrive ~2 s after unkey → sync locked but
    // LDPC failed on nearly every one (manual ACKs, sent later,
    // always decoded — Andy's discriminating test). l2TryDecode
    // zeroes pre-watermark samples at linearization. Fires per frame
    // during a burst (this site is the per-frame TX end), so the
    // watermark naturally ends at true burst end. The monotonic ring
    // counter itself is untouched — dedup identity is unaffected.
    // [BUILD 356 txblank] Watermark extends 1.0 s PAST unkey: the
    // marker-label evidence (2026-08-03, local RX loses each burst's
    // FIRST frame arriving ~2-4 s after its own short ACK TX, while
    // the identical window shape decodes 9/9 on the other machine)
    // points at post-PTT artifacts in the first moment after unkey —
    // inside the un-zeroed region, invisible on the waterfall, but
    // adjacent to frame 1 in the decode window. Earliest legitimate
    // arrival is the peer's turnhold reply at +1.8 s, so +1.0 s
    // blanking keeps 0.8 s of margin and can never zero real signal.
    m_l2ZeroBeforePos = m_l2RingPos.load(std::memory_order_acquire) +
                        12000; // 1.0 s @ 12 kHz ring rate
    m_lastTxStopTime = DriftingDateTime::currentDateTimeUtc();
    if (!m_tx_watchdog) {
        tx_status_label.setStyleSheet("");
        tx_status_label.setText("");
    }

#if IDLE_BLOCKS_TX
    bool shouldContinue = !m_tx_watchdog && prepareNextMessageFrame();
#else
    bool shouldContinue = prepareNextMessageFrame();
#endif

    // [TODO.md #57 build 269] Restore the operator's pre-response
    // outgoing-text draft. The save in onChunkedWantsResponseTx ran
    // just before the response wire text replaced the widget; this is
    // the symmetric un-replace once that response TX has drained.
    //
    // Build 268 set the text synchronously here and produced a blank
    // line above the post-TX strike-through display. JS8's own post-
    // TX styling (the strike-through pass) runs LATER in the event
    // loop, so a synchronous setPlainText() here gets overlaid by
    // that styling. Defer to a singleShot queued back to the GUI
    // thread so the strike-through completes first, then we replace.
    // A 750 ms delay is generous enough to cover the post-stopTx
    // styling cascade without leaving the operator staring at the
    // wire-form response text for long.
    // [BUILD 341 arqSpeed2] Gated on !shouldContinue, same reason as
    // the submode restore below: stopTx runs at EVERY frame boundary,
    // and an ungated end-of-TX action here would fire after frame 1
    // of a multi-frame response — restoring the operator's draft into
    // the box while later frames are still transmitting. ACK / NACK
    // (the only responses that arm this today) are single-frame, so
    // it never bit — but the landmine is now defused uniformly: ALL
    // end-of-TX-only actions in stopTx sit behind this gate.
    // [#146 lockhold] Sampled BEFORE the arm below clears it: the
    // general drain unlock further down must not open the box during
    // the 750 ms restore tail (wire text still displayed there).
    bool const arqRestoreOwed = m_arqResponseRestorePending;
    if (!shouldContinue && m_arqResponseRestorePending &&
        ui->extFreeTextMsgEdit) {
        QString const saved = m_arqResponseSavedText;
        m_arqResponseSavedText.clear();
        m_arqResponseRestorePending = false;
        QPointer<TransmitTextEdit> const widget(ui->extFreeTextMsgEdit);
        QPointer<UI_Constructor> const self(this);
        QTimer::singleShot(750, this, [widget, saved, self]() {
            if (!widget || !self) return;
            // [boxrace 2026-09-04, WM8Q/P field jam] A NEW TX can
            // arm inside this 750 ms window (the relay forward the
            // just-ACKed message triggered) -- writing the draft
            // over an armed box disrupts that TX and can park wire
            // text. Same re-stash pattern as the submode restore
            // below: the blocking TX's own stopTx re-schedules us.
            if (self->m_transmitting || self->m_txFrameCount > 0 ||
                !self->m_txFrameQueue.isEmpty() ||
                self->ui->startTxButton->isChecked()) {
                if (!self->m_arqResponseRestorePending) {
                    self->m_arqResponseSavedText = saved;
                    self->m_arqResponseRestorePending = true;
                }
                qCWarning(chunkedarq_js8)
                    << "[ARQ-RX] outgoing-text restore deferred "
                       "again (TX armed/active); re-stashed";
                return;
            }
            widget->setPlainText(saved);
            // [TODO #146] Response TX over, draft returned — unlock.
            widget->setReadOnly(false);
            qCWarning(chunkedarq_js8)
                << "[ARQ-RX] outgoing-text restore (deferred 750ms):"
                << "chars=" << saved.size();
        });
    }

    // [TODO #73 build 312] Revert to the stashed pre-auto-switch
    // submode 750ms after the response transmits. The speed buttons
    // are disabled during TX so the operator can't race a manual
    // selection into the gap; whatever's in m_nSubMode at this moment
    // is the auto-switch's choice.
    // [BUILD 341 arqSpeed2] Gated on !shouldContinue — stopTx runs at
    // EVERY frame boundary, and the caller-speed QUERY ARQ? reply
    // ("<peer> YES <level>") is TWO frames. Ungated, frame 1's stopTx
    // consumed the stash and scheduled the setSubmode while frame 2
    // was still queued, so the deferred call hit setSubmode's
    // active-TX block and the restore was silently lost (operator-
    // observed 2026-07-17: stuck at caller's speed). Single-frame
    // ACK / NACK behave exactly as before: their first stopTx is
    // already the last.
    if (!shouldContinue && m_arqPreSwitchSubmode != -1) {
        int const stashedMode = m_arqPreSwitchSubmode;
        m_arqPreSwitchSubmode = -1;
        if (m_nSubMode != stashedMode) {
            QPointer<UI_Constructor> const self(this);
            QTimer::singleShot(750, this, [self, stashedMode]() {
                if (!self) return;
                // [BUILD 341.2 restoreRetry] A NEW TX can start inside
                // this 750 ms window (remote log 2026-07-16 21:37:52:
                // relay forward began right after the ACK drained) —
                // setSubmode would be BLOCKED and the one-shot stash
                // lost, leaving the station PERMANENTLY at the
                // caller's speed. If TX is active, RE-STASH instead:
                // the blocking TX's own stopTx drain re-schedules
                // this restore — guaranteed retry, existing machinery.
                // [boxrace 2026-09-04] ARMED (Send checked, frames
                // not yet keyed) counts as active too -- the WM8Q/P
                // jam's speed flip fired in exactly that window.
                if (self->m_transmitting || self->m_txFrameCount > 0 ||
                    !self->m_txFrameQueue.isEmpty() ||
                    self->ui->startTxButton->isChecked()) {
                    if (self->m_arqPreSwitchSubmode == -1) {
                        self->m_arqPreSwitchSubmode = stashedMode;
                    }
                    qCWarning(chunkedarq_js8)
                        << "[ARQ-RX] submode restore deferred again "
                           "(TX active); re-stashed" << stashedMode;
                    return;
                }
                qCWarning(chunkedarq_js8)
                    << "[ARQ-RX] submode restore (deferred 750ms): from="
                    << self->m_nSubMode << "to=" << stashedMode;
                self->setSubmode(stashedMode);
            });
        }
    }
    if (m_nSubMode == Varicode::JS8CallFT2)
        qCDebug(mainwindow_js8) << "[FT2-TX] stopTx: shouldContinue=" << shouldContinue
                   << "m_auto=" << m_auto << "m_txFrameCount=" << m_txFrameCount;
    if (!shouldContinue) {
        // TODO: jsherer - split this up...
#ifdef JS8_ENABLE_FT2
        // FT2 (and a JTTY message): keep message text so user can
        // re-send; JS8: clear it
        if (!waveformTx())
#endif
        ui->extFreeTextMsgEdit->clear();
        // [TODO #331] no arm here: the kept text is already on the
        // countdown from its last change (textChanged)
        // [#146 lockhold] The deferred restore owns the unlock while
        // a response draft is still owed.
        ui->extFreeTextMsgEdit->setReadOnly(arqRestoreOwed);
        update_dynamic_property(ui->extFreeTextMsgEdit, "transmitting", false);
#ifdef JS8_ENABLE_JTTY
        if (m_nSubMode == Varicode::JS8CallJTTY && !m_currentMessage.isEmpty())
            qCWarning(mainwindow_js8) << "[JTTY-TX] done:" << m_currentMessage;
#endif
        // [study replywait] the message went out whole (not halted): its
        // end report says how long its reply is waited for. The COMPOSED
        // text, for the reason given below at the query capture.
        askEnd("message over",
               replyWaitMsFor(m_lastComposedMessage.isEmpty()
                                  ? m_totalTxMessage
                                  : m_lastComposedMessage));
        stopTxMechanical();
        tryRestoreFreqOffset();

        // [#161 querycall] Arm the pending-query state the moment
        // OUR query finishes airing (the reply window starts here).
        //
        // THE ASSEMBLED MESSAGE, not `dt.message()` -- which is ONE
        // FRAME. "@ALLCALL QUERY CALL KP4GBF?" goes out as three
        // frames ("WM8Q: @ALLCALL QUERY CALL" / "KP4GBF?" / "55S") and
        // not one of them contains a complete query, so the match
        // could never succeed and the harvest has never armed once in
        // 332 broadcasts (found 2026-08-24, TODO #178). Falls back to
        // the frame if the accumulator is empty, so a path that does
        // not accumulate is no worse off than before.
        // [#178] The COMPOSED text, not the frame-by-frame
        // accumulator. Instrumented 2026-08-25: the accumulator held
        // "AI5TS? FC5" -- frames two and three -- for a query whose
        // first frame carried the command. Composition is where the
        // message exists whole; this is only where the reply window
        // starts, which is why the arming still happens here.
        captureOutgoingCallQuery(m_lastComposedMessage.isEmpty()
                                     ? m_totalTxMessage
                                     : m_lastComposedMessage);
        // [TODO #260] Same text, same moment, same reason: a relayed
        // ask starts its answer window when it finishes airing.
        noteRelayedAsk(m_lastComposedMessage.isEmpty()
                           ? m_totalTxMessage
                           : m_lastComposedMessage);

        // Notify API clients that the queued transmission block finished.
        // [audit M13] the same text the Last Tx label shows: a JTTY
        // message is plain text, never a JS8 frame to unpack
        sendNetworkMessage("TX.COMPLETE", lastTxText,
                           {{"_ID", QVariant(-1)},
                            {"SUBMODE", m_nSubMode},
                            {"UTC", QVariant(
                                DriftingDateTime::currentDateTimeUtc()
                                    .toMSecsSinceEpoch())}});

        // [reachport] The executor's TX-end anchor -- signal end,
        // the same instant TX.COMPLETE reports to API clients.
        if (m_reach.active)
            reachOnTxComplete();
    }

    // [operator 2026-10-25] flrig PTT reservation for the unkey: PTT drops
    // in stopTx2, TX_SWITCHOFF_DELAY from now -- that is the lead. Only
    // when it really drops (not held into the next frame), and once per
    // unkey (stopTx runs twice at the end of a message).
    // "Held" is recorded HERE, not only in stopTx2: a JTTY piece can key the
    // next one before stopTx2 runs (20:24:41Z: next key-up at +123 ms,
    // stopTx2 due at +200 ms), and that key-up must already know PTT stays
    // down. Same shared rule stopTx2 applies.
    // A JTTY piece followed by another: the next piece keys before the
    // release fires and cancels it (prepareSending), so no unkey comes.
    bool const jttyNextPiece =
        m_nSubMode == Varicode::JS8CallJTTY && m_txFrameCount > 0;
    if (holdPttForNextFrame()) {
        m_pttHeldBetweenFrames = true;
    } else if (!m_flrigUnkeyReserved && !jttyNextPiece) {
        m_flrigUnkeyReserved = true;
        flrigReservePtt("unkey");
    }
    pttReleaseTimer.start(
        TX_SWITCHOFF_DELAY); // end-of-transmission sequencer delay stopTx2
    monitor(true);
    statusUpdate();

    // [BUILD 336 TODO #94] Visible Hail completion. The whole
    // sequence (HAIL + both diag bolts) plays as ONE composite
    // waveform under a single PTT cycle, so the first stopTx after
    // it ends the sequence — no chain state machine, no per-frame
    // re-key, no double-fire guard (clearing the flag is idempotent).
    if (m_visibleHailActive) {
        m_visibleHailActive = false;
        qWarning() << "[FT2-TX] Visible Hail: sequence complete "
                      "(single-TX composite)";
        // [BUILD 336 TODO #87] Remote-triggered hail: put the mode
        // speed back where the operator had it.
        restoreVisibleHailSubmodeIfPending();
    }
}

/**
 *  stopTx2 is called from stopTx to open the PTT
 */
// ONE rule for "PTT stays down into the next frame": stopTx2 applies it,
// and stopTx uses it to decide whether an unkey (and its flrig
// reservation) is coming at all.
// [study heldask 2026-11-27, TODO 369; WM8Q 19:15:43Z: message 5 ended, an
// API client queued "@ALLCALL ACK" 90 ms later, inside TX_SWITCHOFF_DELAY;
// Hold PTT kept the radio keyed for the new message's frames, the new message
// asked, the Arbiter answered "waits (radio keyed)" -- keyed by us -- and the
// radio stayed keyed and silent for 1 min 55 s] PTT is held into the next
// frame only when that frame is already cleared to key: the asking is not in
// force (no Arbiter), or its message holds a grant, or it is a frame of our
// own ARQ session entered under a grant. A frame that still has to ask gets
// its key-up after its grant, on a radio we have un-keyed.
bool UI_Constructor::nextFrameClearedToKey() const {
    return m_askLease.hasExpired() || m_askGrantedId != 0 ||
           // [Build 530 arqsession] THIS session's grant (0 = no session)
           (m_chunkedArq && m_chunkedArq->txSessionSerial() != 0 &&
            m_chunkedArq->txSessionSerial() == m_arqGrantedSession);
}

bool UI_Constructor::holdPttForNextFrame() const {
    return !m_tune && m_config.hold_ptt() && m_txFrameCount > 0 &&
           nextFrameClearedToKey();
}

void UI_Constructor::stopTx2() {
    // GM8JCF: m_txFrameCount is set to the number of frames to be transmitted
    // when the send button is pressed and remains at that count until the last
    // frame is transmitted. So, we keep the PTT ON so long as m_txFrameCount is
    // non-zero

    qCDebug(mainwindow_js8) << "stopTx2 frames left" << m_txFrameCount;

    // If we're holding the PTT and there are more frames to transmit, do not
    // emit the PTT signal
    if (holdPttForNextFrame()) {
        m_pttHeldBetweenFrames = true; // [flrig reservation] no key-up next
        return;
    }

    // Otherwise, emit the PTT signal
    emitPTT(false);

    // [operator 2026-10-25] flrig PTT reservation for the NEXT frame of an
    // ARQ / native file-transfer burst: those frames key at a known moment
    // (MIN_ARQ_PTT_INTERVAL_MS = 3750 ms after the previous key-up; frames
    // run ~3.1 s, so ~450 ms after this unkey). Sent 100 ms after the unkey
    // (CHOSEN; flrig took 42 ms to process an unkey on the IC-7300), because
    // flrig ends any reservation when it handles a PTT request -- arriving
    // before this unkey, it would be cancelled by it. The first frame after
    // the peer's ACK is not predictable and gets none.
    if (m_nSubMode == Varicode::JS8CallFT2 && m_txFrameCount > 0 &&
        m_chunkedArq && m_chunkedArq->hasActiveSession()) {
        QTimer::singleShot(100, this, [this]() {
            if (m_iptt == 0) flrigReservePtt("next ARQ frame");
        });
    }
}

void UI_Constructor::TxAgain() { auto_tx_mode(true); }

// [TODO #235 phase 1] The snapshot is keyed by the standard entry the
// dial was sitting on (exact Hz), not by band. The band table IS part
// of it again since 2026-09-19 (rule 4 reversed): the dial is exact so
// its offsets are valid, and its rows carry their own timestamps.
void UI_Constructor::cacheActivity(QString key) {
    m_callActivityBandCache[key] = m_callActivity;
    m_bandActivityBandCache[key] = m_bandActivity; // [#235 rule 4 reversed]
#ifdef JS8_ENABLE_JTTY
    // beside the JS8 rows. [jttyband] A message still growing (First, no
    // Last) is not kept: its final update will be dropped as another
    // dial's, so the item would stay half-received in the cache forever.
    {
        auto lines = m_jttyActivity;
        for (auto it = lines.begin(); it != lines.end();) {
            it.value().removeIf([](ActivityDetail const &d) {
                return d.submode == Varicode::JS8CallJTTY &&
                       !(d.bits & Varicode::JS8CallLast);
            });
            it = it.value().isEmpty() ? lines.erase(it) : std::next(it);
        }
        m_jttyActivityBandCache[key] = lines;
    }
    m_jttyRowCallBandCache[key] = m_jttyRowCall;
    m_jttyCallActivityBandCache[key] = m_jttyCallActivity;
#endif
    m_rxTextBandCache[key] = ui->textEditRX->toHtml();
    m_heardGraphIncomingBandCache[key] = m_heardGraphIncoming;
    m_heardGraphOutgoingBandCache[key] = m_heardGraphOutgoing;
}

void UI_Constructor::restoreActivity(QString key) {
    if (m_callActivityBandCache.contains(key)) {
        m_callActivity = m_callActivityBandCache[key];
    }

    // [#235 rule 4 REVERSED, operator 2026-09-19: "implement that now"]
    // The band table comes back with the other panes. Its rows keep
    // their own timestamps, so the Age column is true and the aging
    // filter hides what is stale; the dial is exact, so the offsets
    // are valid. See the cache member's comment in mainwindow.h.
    if (m_bandActivityBandCache.contains(key)) {
        m_bandActivity = m_bandActivityBandCache[key];
    }
#ifdef JS8_ENABLE_JTTY
    if (m_jttyActivityBandCache.contains(key)) {
        m_jttyActivity = m_jttyActivityBandCache[key];
    }
    if (m_jttyRowCallBandCache.contains(key)) {
        m_jttyRowCall = m_jttyRowCallBandCache[key];
    }
    if (m_jttyCallActivityBandCache.contains(key)) {
        m_jttyCallActivity = m_jttyCallActivityBandCache[key];
    }
#endif

    if (m_rxTextBandCache.contains(key)) {
        ui->textEditRX->setHtml(m_rxTextBandCache[key]);
        // [operator 2026-09-19] "when restoring the convo window,
        // scroll to the end": the newest line is what the operator
        // returns to. Cursor to the end now, and the scroll bar to
        // its maximum once the document has laid out (the range is
        // not final inside setHtml).
        auto c = ui->textEditRX->textCursor();
        c.movePosition(QTextCursor::End);
        ui->textEditRX->setTextCursor(c);
        ui->textEditRX->ensureCursorVisible();
        QTimer::singleShot(0, ui->textEditRX, [edit = ui->textEditRX]() {
            edit->verticalScrollBar()->setValue(
                edit->verticalScrollBar()->maximum());
        });
    }

    if (m_heardGraphIncomingBandCache.contains(key)) {
        m_heardGraphIncoming = m_heardGraphIncomingBandCache[key];
    }

    if (m_heardGraphOutgoingBandCache.contains(key)) {
        m_heardGraphOutgoing = m_heardGraphOutgoingBandCache[key];
    }

    displayActivity(true);
}

// [TODO #235 phase 1] "On a standard frequency" means EXACT (operator
// 2026-09-11: "we're all on CAT control"): the dial is set by CAT to
// the entry's Hz, so any move off it, 250 Hz or 10 Hz, is leaving.
// JS8 and ALL entries; region is not consulted (an entry is an entry).
// [#235 2026-09-19] Modes::ALL counts too, same rule as
// autoRouteGroupForDial below: a hand-added row defaults to "All" in
// Settings, and requiring JS8 exactly meant such an entry never cached
// or restored its call list and RX pane (user report, 7.115 <-> 14.115).
QString UI_Constructor::standardEntryKey(Frequency dial) const {
    if (dial <= 0)
        return QString{};
    for (auto const &it : m_config.frequencies()->frequency_list())
        if ((it.mode_ == Modes::JS8 || it.mode_ == Modes::ALL
#ifdef JS8_ENABLE_JTTY
             // [JTTY, operator 2026-10-12] a JTTY frequency is an entry
             // too: its panes cache and restore, and moving between two
             // JTTY frequencies raises a transition (the mode lock).
             || it.mode_ == Modes::JTTY || it.mode_ == Modes::JS8_JTTY
#endif
             ) &&
            it.frequency_ == dial)
            return QString::number(dial);
    return QString{};
}

// [TODO #235 phase 1, rule 9] see mainwindow.h. The startup restore of
// the saved call list (SsCallActivity) runs in readSettings before any
// rig state exists -- dialFrequency() is 0 there -- and must pass.
bool UI_Constructor::decodeDialIsCurrent(int decodeDial) {
    auto const dial = operatingDial(); // [#256]
    return decodeDial <= 0 || dial == 0 ||
           static_cast<Frequency>(decodeDial) == dial;
}

// [TODO #237] first JS8 entry on the exact dial that carries a group
// [#261 2026-09-20] ONE authority for "the group of the entry on this
// dial" -- auto-route's shout target and the congestion window's
// @MAGNET policy read the same predicate (the 2026-09-19 miss was two
// copies of this test drifting apart).
QString UI_Constructor::entryGroup(Frequency dial) const {
    // [#254 2026-09-18, operator agreed] Modes::ALL counts too: an
    // "all modes" entry includes JS8, and requiring JS8 exactly meant a
    // group set on an ALL entry was accepted in Settings and then
    // silently ignored here.
    for (auto const &it : m_config.frequencies()->frequency_list())
        if ((it.mode_ == Modes::JS8 || it.mode_ == Modes::ALL
#ifdef JS8_ENABLE_JTTY
             || it.mode_ == Modes::JS8_JTTY // a JS8 frequency too
#endif
             ) &&
            it.frequency_ == dial && !it.group_.isEmpty())
            return it.group_;
    return QString{};
}

QString UI_Constructor::autoRouteGroupForDial() const {
    return entryGroup(
        const_cast<UI_Constructor *>(this)->operatingDial()); // [#256]
}

// [TODO #235 phase 1] Leaving a standard entry: snapshot its call list,
// RX pane and heard graphs, then clear band table + RX pane + call
// list (offsets and SNRs measured at that dial mean nothing at the new
// one). Arriving at an entry: clear again, then restore that entry's
// snapshot (call list with its ORIGINAL timestamps, so the ages shown
// are true; RX pane; heard graphs). Band table stays blank on return
// (rule 4). Off-entry to off-entry never gets here (same empty key).
// Startup (no previous band) clears only when the operator asked for
// it, exactly as the band path always did.
void UI_Constructor::applyEntryTransition(QString const &entryKey,
                                          bool bandChanged) {
    bool const startup = m_lastBand.isEmpty() && m_lastEntryKey.isEmpty();
    // [#277 2026-09-26] The VALUES that produced this decision. Without
    // them a spurious transition cannot be told from a real dial move
    // after the fact: the 2026-09-26 blip at 18:37:54 left no way to
    // know whether the rig had moved or been misread. dial is what
    // operatingDial() returned and keyed the decision; rig is what the
    // radio actually reported; nominal and txNominal say whether a
    // transmit artifact was in play (equal = none).
    qWarning() << "[ENTRY] transition"
               << (m_lastEntryKey.isEmpty() ? QStringLiteral("off-entry")
                                            : m_lastEntryKey)
               << "->"
               << (entryKey.isEmpty() ? QStringLiteral("off-entry")
                                      : entryKey)
               << "band changed=" << bandChanged
               << "| dial=" << operatingDial() << "rig=" << dialFrequency()
               << "nominal=" << m_freqNominal
               << "txNominal=" << m_freqTxNominal
               << "ptt=" << m_rigState.ptt() << "tx=" << m_transmitting;
    // [entryoffset] Leaving an entry keeps the offset used there. Not while
    // an API move with its own offset is under way: that offset was set the
    // moment the request came, before this move, and belongs to the new
    // dial; the entry left was saved when the request came.
    if (!m_lastEntryKey.isEmpty() && !m_offsetGivenDial)
        m_entryOffset[m_lastEntryKey] = operatorOffset();
    if (!m_lastEntryKey.isEmpty())
        cacheActivity(m_lastEntryKey);
    if (!startup || m_config.reset_activity())
        clearActivity(/*keepOutgoingBox=*/!bandChanged);
    // [TODO #303, operator 2026-10-17] A new frequency deselects the
    // call: the station was picked from the activity of the old one.
    if (!startup && !m_selectedCallsign.isEmpty())
        clearCallsignSelected();
    m_lastEntryKey = entryKey;
    if (!entryKey.isEmpty())
        restoreActivity(entryKey);
    // [entryoffset] Arriving at an entry brings back the offset last used
    // there, unless the move came with its own offset (API DIAL + OFFSET),
    // which then stays and becomes this entry's. A dial off the list keeps
    // whatever offset is in use.
    Frequency const dial = operatingDial(); // [#256]
    if (m_offsetGivenDial && m_offsetGivenDial == dial) {
        qWarning() << "[ENTRY] offset" << freq() << "given with the dial"
                   << dial << "-- kept";
        m_offsetGivenDial = 0;
    } else if (!entryKey.isEmpty()) {
        if (auto const o = m_entryOffset.constFind(entryKey);
            o != m_entryOffset.cend() && *o != freq()) {
            int const before = freq();
            setFreqOffsetForRestore(*o, false);
            if (freq() == *o)
                qWarning() << "[ENTRY] offset restored" << before << "->"
                           << *o << "for entry" << entryKey;
            else
                qWarning() << "[ENTRY] offset" << *o << "for entry" << entryKey
                           << "not restored (a message is queued; offset stays"
                           << freq() << ")";
        }
    }
#ifdef JS8_ENABLE_JTTY
    // [JTTY, operator 2026-10-12] A JTTY frequency forces JTTY mode;
    // elsewhere the Mode menu chooses it. The transition machine
    // handles the frequency half.
    applyJttyModeTransition();
    // The HB availability depends on the frequency now, not only on
    // the mode, so a transition without a mode change refreshes it too.
    prepareHeartbeatMode(canCurrentModeSendHeartbeat() &&
                         ui->actionModeJS8HB->isChecked());
    ui->actionModeJS8HB->setEnabled(canCurrentModeSendHeartbeat());
#endif
}

#ifdef JS8_ENABLE_JTTY
// Arriving on a JTTY frequency stashes the operator's speed and forces
// JTTY mode; leaving one is the symmetric counterpart: the stash is
// restored. setSubmode refuses during an active TX; the stash is then
// kept and the switch retried once per second until it is allowed
// (audit M3). Idempotent, called on every entry transition and by that
// retry. The Mode menu's own choice of JTTY mode needs no stash:
// the operator picks the way back like any other speed.
void UI_Constructor::applyJttyModeTransition() {
    bool const nowJtty = onJttyFrequency();
    // [audit M3, operator 2026-10-14] setSubmode refuses while we
    // transmit or have messages queued. The remembered speed is kept
    // until the switch has HAPPENED, and a refused switch is retried by
    // the once-per-second update as soon as a speed change is allowed
    // (m_jttyTransitionPending). Before, leaving lost the remembered
    // speed, and arriving left JTTY conventions at a JS8 speed.
    m_jttyTransitionPending = false;
    if (nowJtty) {
        if (m_jttyFreqPrevSubmode < 0) {
            m_jttyFreqPrevSubmode = m_nSubMode;
            m_jttyFreqPrevModeItem = ui->actionModeJTTY->isChecked();
            qWarning() << "[JTTY] JTTY frequency" << operatingDial()
                       << "-- forcing JTTY mode, stashed speed" << m_jttyFreqPrevSubmode
                       << "jtty mode" << m_jttyFreqPrevModeItem;
        }
        // The frequency wins over the menu: setSubmode checks the
        // JTTY MODE item while onJttyFrequency() holds.
        if (m_nSubMode != Varicode::JS8CallJTTY || !ui->actionModeJTTY->isChecked())
            setSubmode(Varicode::JS8CallJTTY);
        if (m_nSubMode != Varicode::JS8CallJTTY) {
            m_jttyTransitionPending = true;
            qWarning() << "[JTTY] switch to JTTY refused (TX busy) -- retry pending";
        }
    } else if (m_jttyFreqPrevSubmode >= 0) {
        int const prev = m_jttyFreqPrevSubmode;
        bool const prevModeItem = m_jttyFreqPrevModeItem;
        qWarning() << "[JTTY] left the JTTY frequency -- restoring speed" << prev
                   << "jtty mode" << prevModeItem;
        if (m_nSubMode != prev)
            setSubmode(prev);
        if (m_nSubMode != prev) {
            // refused: keep what is remembered and try again
            m_jttyTransitionPending = true;
            qWarning() << "[JTTY] speed restore refused (TX busy) -- retry pending";
            refreshJttyModeIndicators();
            return;
        }
        m_jttyFreqPrevSubmode = -1;
        m_jttyFreqPrevModeItem = false;
        // [audit M2, operator 2026-10-14] The speed is back, but JTTY
        // speed and JTTY mode are the same speed: which Mode-menu entry
        // was checked is restored too. Leaving 7.090 for 7.078 in JS8
        // mode at JTTY speed used to stay in JTTY mode. (A JS8 frequency
        // forces JS8 mode below anyway.)
        if (m_nSubMode == Varicode::JS8CallJTTY &&
            ui->actionModeJTTY->isChecked() != prevModeItem) {
            ui->actionModeJTTY->setChecked(prevModeItem);   // explicit pair
            ui->actionModeJS8JTTY->setChecked(!prevModeItem);
        }
    }
    // [operator 2026-10-12] The symmetric half: a JS8 (or ALL, or
    // unlisted) frequency forces JS8 MODE; only a JS8+JTTY entry leaves
    // the choice to the menu. The transport stays: JTTY mode becomes
    // the JTTY speed under JS8 conventions.
    if (!nowJtty && !onSharedJttyFrequency() && ui->actionModeJTTY->isChecked()) {
        qWarning() << "[JTTY] JS8 frequency" << operatingDial()
                   << "-- forcing JS8 mode (JTTY speed kept)";
        ui->actionModeJTTY->setChecked(false);   // explicit pair, see setupJS8
        ui->actionModeJS8JTTY->setChecked(true);
    }
    refreshJttyModeIndicators();
}

// [operator 2026-10-12] Everything that shows WHICH MODE we are in,
// refreshed at the two places the mode can change: the entry
// transition (frequency) and setupJS8 (menu, API, caller-speed).
//   - the Spots Map draws the spots of this mode;
//   - the offset label under the frequency reads "1500 Hz, JS8|JTTY";
//   - the status button says "JTTY" in JTTY mode (updateModeButtonText).
void UI_Constructor::refreshJttyModeIndicators() {
    bool const jtty = jttyMode();
    // [TODO #303, operator 2026-10-17] A mode change deselects the call,
    // as a frequency change does. This function also runs on every speed
    // change (setupJS8), so the mode it last showed is remembered to
    // tell a mode change from those.
    if (jtty != m_jttyModeShown) {
        m_jttyModeShown = jtty;
        if (!m_selectedCallsign.isEmpty()) clearCallsignSelected();
    }
    if (m_spotMapWindow)
        m_spotMapWindow->setModeContext(jtty ? QStringLiteral("JTTY")
                                             : QStringLiteral("JS8"));
    if (m_wideGraph)
        m_wideGraph->setJttyMode(jtty); // the green band bar, Timing tab
    // [operator 2026-10-20] JTTY mode has no ARQ, no inbox and no JS8 time
    // drift: those View items are disabled. Their checked state is left
    // as it is, so JS8 mode finds them where they were.
    ui->actionShow_ARQ_Monitor->setEnabled(!jtty);
    ui->actionShow_Message_Inbox->setEnabled(!jtty);
    ui->actionShow_Waterfall_Time_Drift_Controls->setEnabled(!jtty);
    if (m_stationMonitorAction)
        // [operator 2026-10-13] monitors are back in JTTY mode
        m_stationMonitorAction->setEnabled(true);
    displayDialFrequency();
    updateModeButtonText();
    updateModeStatusLabel(); // [TODO #311] "Subspace RX off: JTTY frequency"
    // [audit M1(a), operator 2026-10-14] A mode change changes which
    // list is shown and how rows are labelled, and is not a new message:
    // both panes are redrawn. Deferred one event-loop turn -- this also
    // runs from setupJS8 during start-up and from the entry restore,
    // which renders BEFORE the transition that calls here.
    ++m_callActivityVersion;
    QTimer::singleShot(0, this, [this]() { displayActivity(true); });
}
#endif

void UI_Constructor::clearActivity(bool keepOutgoingBox) {
    qCDebug(mainwindow_js8) << "clear activity";

    m_callSeenHeartbeat.clear();
    m_compoundCallCache.clear();
    m_rxCallCache.clear();
    m_rxCallQueue.clear();
    m_rxRecentCache.clear();
    if (!m_rxDirectedCache.isEmpty())
        qWarning() << "[DIRMARK] cleared all by clearActivity";
    m_rxDirectedCache.clear();
    m_rxCommandQueue.clear();
    m_lastTxMessage.clear();

    refreshInboxCounts();


    clearBandActivity();
    clearRXActivity(keepOutgoingBox);
    clearCallActivity();

    // [TODO #132, operator 2026-09-19: "implement the erase now"] The
    // waterfall clears with the three panes: its traces and labels
    // belong to the dial they were painted at, exactly like the band
    // table's offsets. One place, so every caller of clearActivity
    // (entry transition, band change, Clear All Activity) agrees.
    if (m_wideGraph)
        m_wideGraph->clearWaterfall();

    displayActivity(true);
}

void UI_Constructor::clearBandActivity() {
    qCDebug(mainwindow_js8) << "clear band activity";
    m_bandActivity.clear();
#ifdef JS8_ENABLE_JTTY
    m_jttyActivity.clear();
    m_jttyRowCall.clear();
    m_jttyGrowing.clear(); // [jttyband] their items went with the lines
#endif
    ui->tableWidgetRXAll->setRowCount(0);


    displayBandActivity();
}

void UI_Constructor::clearRXActivity(bool keepOutgoingBox) {
    qCDebug(mainwindow_js8) << "clear rx activity";

    m_rxFrameBlockNumbers.clear();
    m_rxActivityQueue.clear();
#ifdef JS8_ENABLE_JTTY
    m_jttyProvisional.clear(); // [jttyprogress] their lines go with the pane
    m_jttyLineOfMessage.clear(); // [jttyappend] so do the lines a piece could join
#endif

    ui->textEditRX->clear();

    // [TODO #235 phase 1] a dial step off a standard entry is not a
    // reason to lose a half-typed message
    if (keepOutgoingBox)
        return;

    // make sure to clear the read only and transmitting flags so there's always
    // a "way out"
    ui->extFreeTextMsgEdit->clear();
    ui->extFreeTextMsgEdit->setReadOnly(false);
    update_dynamic_property(ui->extFreeTextMsgEdit, "transmitting", false);
}

void UI_Constructor::clearCallActivity() {
    qCDebug(mainwindow_js8) << "clear call activity";

    m_callActivity.clear();
#ifdef JS8_ENABLE_JTTY
    m_jttyCallActivity.clear();
#endif

    m_heardGraphIncoming.clear();
    m_heardGraphOutgoing.clear();

    ui->tableWidgetCalls->setRowCount(0);

    bool showIconColumn = false;
    createGroupCallsignTableRows(ui->tableWidgetCalls, "", showIconColumn);


    displayCallActivity();
}

void UI_Constructor::createGroupCallsignTableRows(QTableWidget *table,
                                                  QString const &selectedCall,
                                                  bool &showIconColumn) {
    int count = 0;
    auto now = DriftingDateTime::currentDateTimeUtc();
    int callsignAging = m_config.callsign_aging();

    int startCol = 1;

    foreach (auto cd, m_callActivity.values()) {
        if (cd.call.trimmed().isEmpty()) {
            continue;
        }
        if (callsignAging &&
            cd.utcTimestamp.secsTo(now) / 60 >= callsignAging) {
            continue;
        }
        count++;
    }

    table->horizontalHeaderItem(startCol)->setText(
        count == 0 ? columnLabel("Callsigns")
                   : QString(columnLabel("Callsigns (%1)")).arg(count));

    if (!m_config.avoid_allcall()) {
        table->insertRow(table->rowCount());

        auto emptyItem = new QTableWidgetItem("");
        emptyItem->setData(Qt::UserRole, QVariant("@ALLCALL"));
        table->setItem(table->rowCount() - 1, 0, emptyItem);

        auto item = new QTableWidgetItem(QString("@ALLCALL"));
        item->setData(Qt::UserRole, QVariant("@ALLCALL"));

        table->setItem(table->rowCount() - 1, startCol, item);
        table->setSpan(table->rowCount() - 1, startCol, 1,
                       table->columnCount());
        if (selectedCall == "@ALLCALL") {
            table->item(table->rowCount() - 1, 0)->setSelected(true);
            table->item(table->rowCount() - 1, startCol)->setSelected(true);
        }
    }

    auto groups = m_config.my_groups().values();
    std::sort(groups.begin(), groups.end());
    foreach (auto group, groups) {
        int col = 0;
        table->insertRow(table->rowCount());

        bool hasMessage = m_rxInboxCountCache.value(group, 0) > 0;

        auto iconItem = new QTableWidgetItem(hasMessage ? "\u2691" : "");
        iconItem->setData(Qt::UserRole, QVariant(group));
        iconItem->setToolTip(hasMessage ? "Message Available" : "");
        iconItem->setTextAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
        table->setItem(table->rowCount() - 1, col++, iconItem);
        if (hasMessage) {
            showIconColumn = true;
        }

        auto item = new QTableWidgetItem(group);
        item->setData(Qt::UserRole, QVariant(group));
        item->setToolTip(generateCallDetail(group));
        table->setItem(table->rowCount() - 1, col, item);
        table->setSpan(table->rowCount() - 1, col, 1, table->columnCount());

        if (selectedCall == group) {
            table->item(table->rowCount() - 1, 0)->setSelected(true);
            table->item(table->rowCount() - 1, col)->setSelected(true);
        }
    }
}

void UI_Constructor::displayTextForFreq(QString text, int freq, QDateTime date,
                                        bool isTx, bool isNewLine,
                                        bool isLast, int submode) {
    // ChunkedArq filter: suppress raw chunked-DATA wire-form text from
    // ever reaching the conversation panel. Multiple code paths feed
    // this function (processCommandActivity, processRxActivity,
    // buffered/incremental display); intercepting at each was leaking
    // raw markers in one corner or another. Filtering at the single
    // chokepoint guarantees suppression. The chunkAdded slot's clean
    // "<peer>: <body> (CC/TT)" line and the messageDelivered slot's
    // final " body ♦" summary have no `#NN.CC/TT.HHHH` marker, so
    // they pass through unaffected.
    //
    // Cheap fast-path check: only run the full regex if the text
    // contains `#` and a digit. Saves regex cost on the >99% of frames
    // that aren't chunked.
    // NOTE: prior versions tried to suppress raw chunked-DATA wire
    // markers ("#NN.CC/TT.HHHH") here. Backed out 2026-06-04: by the
    // time a marker-bearing frame reaches displayTextForFreq, earlier
    // body-fragment frames have already painted via typeahead. Erasing
    // the prior block looked clean per-chunk but stripped legitimate
    // typeahead content. Per operator call: let the in-band markers
    // ride — ham operators are already used to seeing coded protocol
    // traffic on JS8. The clean assembled summary at messageDelivered
    // (the "♦" line) is what matters for post-QSO readback.
    int lowFreq = freq / 10 * 10;
    int highFreq = lowFreq + 10;

    int block = -1;

    if (m_rxFrameBlockNumbers.contains(freq)) {
        block = m_rxFrameBlockNumbers[freq];
    } else if (m_rxFrameBlockNumbers.contains(lowFreq)) {
        block = m_rxFrameBlockNumbers[lowFreq];
        freq = lowFreq;
    } else if (m_rxFrameBlockNumbers.contains(highFreq)) {
        block = m_rxFrameBlockNumbers[highFreq];
        freq = highFreq;
    }

    qCDebug(mainwindow_js8) << "existing block?" << block << freq;

    if (isNewLine) {
        m_rxFrameBlockNumbers.remove(freq);
        m_rxFrameBlockNumbers.remove(lowFreq);
        m_rxFrameBlockNumbers.remove(highFreq);
        block = -1;
    }

    block = writeMessageTextToUI(date, text, freq, isTx, submode, block);

    // never cache tx or last lines
    if (/*isTx || */ isLast) {
        // [#156 blockclear 2026-08-16] End THIS offset's continuation
        // only. The old whole-map clear() ("always progressing
        // forward" — single-conversation-era design) wiped every
        // other in-progress message's line state, so in a
        // multi-station pile-up (@SUBSPACE GRID?) only the FIRST
        // tail processed — frequency order, i.e. the lowest-offset
        // station — composed onto its header line; every station
        // above fragmented to a standalone line. Log-proven
        // 2026-08-16 21:19Z (band activity clean, convo fragmented).
        // [#242 stalekey 2026-09-15] ... and every OTHER key this line
        // was registered under. Each frame registers its own exact
        // offset, so a message whose frames wandered 1301/1301/1300
        // left "1301 -> this line" behind when it closed on 1300; a
        // later message's frame at exactly 1301 then hit the finished
        // line and split onto a new one (log-proven, WM8Q 02:49/02:53Z).
        // One rule: a closed line owns no keys.
        m_rxFrameBlockNumbers.remove(freq);
        m_rxFrameBlockNumbers.remove(lowFreq);
        m_rxFrameBlockNumbers.remove(highFreq);
        m_rxFrameBlockNumbers.removeIf(
            [block](auto const &it) { return it.value() == block; });
    } else {
        m_rxFrameBlockNumbers.insert(freq, block);
        m_rxFrameBlockNumbers.insert(lowFreq, block);
        m_rxFrameBlockNumbers.insert(highFreq, block);
    }
}

void UI_Constructor::writeNoticeTextToUI(QDateTime date, QString text) {
    auto c = ui->textEditRX->textCursor();
    c.movePosition(QTextCursor::End);
    if (c.block().length() > 1) {
        c.insertBlock();
    }

    text = text.toHtmlEscaped();
    c.insertBlock();
    c.insertHtml(QString("<strong>%1 - %2</strong>")
                     .arg(date.time().toString())
                     .arg(text));

    c.movePosition(QTextCursor::End);

    ui->textEditRX->ensureCursorVisible();
    ui->textEditRX->verticalScrollBar()->setValue(
        ui->textEditRX->verticalScrollBar()->maximum());
}

int UI_Constructor::writeMessageTextToUI(QDateTime date, QString text, int freq,
                                         bool isTx, int submode, int block) {
    auto c = ui->textEditRX->textCursor();

    // find an existing block (that does not contain an EOT marker)
    bool found = false;
    if (block != -1) {
        QTextBlock b = c.document()->findBlockByNumber(block);
        c.setPosition(b.position());
        c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);

        auto blockText = c.selectedText();
        c.clearSelection();
        c.movePosition(QTextCursor::EndOfBlock, QTextCursor::MoveAnchor);

        if (!blockText.contains(m_config.eot())) {
            // Check if the existing block's mode matches the incoming submode
            // Don't append FT2 text to a Normal block or vice versa
            bool blockIsFT2 = blockText.startsWith(QString::fromUtf8("\xe2\x9a\xa1"));
            bool incomingIsFT2 = (submode == Varicode::JS8CallFT2);
            if (blockIsFT2 == incomingIsFT2)
                found = true;
        }
    }

    if (!found) {
        c.movePosition(QTextCursor::End);
        if (c.block().length() > 1) {
            c.insertBlock();
        }
    }

    // fixup duplicate acks
    auto tc = c.document()->find(text);
    if (!tc.isNull() && tc.selectedText() == text &&
        (text.contains(" ACK ") || text.contains(" HEARTBEAT SNR "))) {
        tc.select(QTextCursor::BlockUnderCursor);

        if (tc.selectedText().trimmed().startsWith(date.time().toString())) {
            qCDebug(mainwindow_js8)
                << "found" << tc.selectedText() << "so not displaying...";
            return tc.blockNumber();
        }
    }

    // Don't cross TX/RX boundary — each gets its own block
    if (found && isTx != (c.block().userState() == State::TX))
        found = false;

    if (found) {
        c.clearSelection();
        c.insertText(text);
    } else {
        text = text.toHtmlEscaped();
        text = text.replace("\n", "<br/>");
        text = text.replace("  ", "&nbsp;&nbsp;");
        c.insertBlock();
        // Mode indicator: ⚡ for FT2/Subspace, first letter for
        // standard modes ([stamon] one authority: Submode::indicator)
        c.insertHtml(QString("%1 - %2 - (%3) - %4")
                         .arg(JS8::Submode::indicator(submode))
                         .arg(date.time().toString())
                         .arg(freq)
                         .arg(text));
        // [#248 eraseid] stamp the line with its identity (document
        // owns the data)
        c.block().setUserData(new RxLineData(freq, date));
    }

    if (isTx) {
        c.block().setUserState(State::TX);
        highlightBlock(c.block(), m_config.tx_text_font(),
                       m_config.color_tx_foreground(), QColor(Qt::transparent));
    } else {
        c.block().setUserState(State::RX);
        highlightBlock(c.block(), m_config.rx_text_font(),
                       m_config.color_rx_foreground(), QColor(Qt::transparent));
    }

    ui->textEditRX->ensureCursorVisible();
    ui->textEditRX->verticalScrollBar()->setValue(
        ui->textEditRX->verticalScrollBar()->maximum());
    // [operator 2026-10-20] ...and again once the line is laid out: a long
    // line wraps after this point, and the scroll above landed a line or
    // two short of the bottom (cf. restoreActivity)
    QTimer::singleShot(0, this, [this]() {
        auto *s = ui->textEditRX->verticalScrollBar();
        s->setValue(s->maximum());
    });

    // [operator 2026-10-17, "MY LAST TX DID NOT GO TO CONVO WINDOW"] Where
    // each sent line lands: a TX at 1996 Hz left no line anywhere, and
    // nothing recorded where it went.
    if (isTx)
        qWarning() << "[RXPANE] tx line" << freq << "Hz block" << block
                   << "->" << c.blockNumber() << "of"
                   << c.document()->blockCount()
                   << (found ? "joined" : "new") << "text=" << text.left(40);

    return c.blockNumber();
}

// [#248 eraseid 2026-09-16] The assembled directed message replaces
// its own live line. Inherited code (JS8Call 2.2.0) located that line
// by searching BACKWARD for the last line containing the message's
// HH:MM:SS text, with the offset guard commented out -- so when two
// headers arrived in the same second (16:58:26Z, 2359 to us and 2192
// to W0IFM) the search hit the OTHER station's line: KR1FLE's header
// and two payload frames were erased, the 2359 live line was left
// standing beside its assembled copy (one #176 "line twice"
// mechanism), and KR1FLE's later frames opened a headerless line.
// Now: the line is found by the identity stamp written when it was
// opened -- same 10-Hz bucket AND same HH:MM:SS -- and if no such
// line exists nothing is erased (a duplicate line is recoverable, an
// erased one is not). The blank spacer block that precedes every
// message line is removed with it, exactly as before, and every
// registered block number above the erased lines moves up by the
// number of blocks removed (the inherited code never adjusted them:
// after any erase, all in-progress lines above the hole appended to
// their neighbour's line).
bool UI_Constructor::eraseRxLineForMessage(int offset, QDateTime const &date) {
    auto *doc = ui->textEditRX->document();
    int const lowKey = offset / 10 * 10;
    QString const hhmmss = date.time().toString();

    for (QTextBlock b = doc->lastBlock(); b.isValid(); b = b.previous()) {
        if (b.userState() != State::RX)
            continue;
        auto const *id = dynamic_cast<RxLineData const *>(b.userData());
        if (!id)
            continue;
        if (id->offset != offset && qAbs(id->offset / 10 * 10 - lowKey) > 10)
            continue;
        if (id->date.time().toString() != hhmmss)
            continue;

        int const blockNo = b.blockNumber();
        int const blocksBefore = doc->blockCount();

        QTextCursor c(b);
        c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        qCDebug(mainwindow_js8)
            << "[#248] erasing live line by identity" << offset << hhmmss
            << c.selectedText().toUpper();
        c.removeSelectedText();
        // the block separator, then the blank spacer block before it
        c.deletePreviousChar();
        if (c.block().length() <= 1 && c.block().previous().isValid())
            c.deletePreviousChar();

        int const removed = blocksBefore - doc->blockCount();
        m_rxFrameBlockNumbers.removeIf(
            [blockNo](auto const &it) { return it.value() == blockNo; });
        for (auto it = m_rxFrameBlockNumbers.begin();
             it != m_rxFrameBlockNumbers.end(); ++it) {
            if (it.value() > blockNo)
                it.value() -= removed;
        }
        return true;
    }
    return false;
}

#ifdef JS8_ENABLE_JTTY
// [jttyprogress, operator 2026-10-20] The sibling of the erase above: a
// line found by the SAME identity (10-Hz bucket and HH:MM:SS) gets new
// text IN PLACE -- same block, same header, same identity -- so a JTTY
// message growing frame by frame stays where it was first printed.
// False when no such line exists (the window was cleared meanwhile).
bool UI_Constructor::rewriteRxLineText(int offset, QDateTime const &date,
                                       QString text, int submode) {
    auto *doc = ui->textEditRX->document();
    int const lowKey = offset / 10 * 10;
    QString const hhmmss = date.time().toString();
    for (QTextBlock b = doc->lastBlock(); b.isValid(); b = b.previous()) {
        if (b.userState() != State::RX)
            continue;
        auto const *id = dynamic_cast<RxLineData const *>(b.userData());
        if (!id)
            continue;
        if (id->offset != offset && qAbs(id->offset / 10 * 10 - lowKey) > 10)
            continue;
        if (id->date.time().toString() != hhmmss)
            continue;
        int const shownFreq = id->offset;
        // [operator 2026-10-20] "a line or two short of the bottom, and
        // manually scrolling to the bottom gets undone each frame": the
        // rewrite empties the line for a moment, the document shrinks, and
        // the scroll bar is clamped up. Whoever was AT the bottom is put
        // back there once the new text is laid out; whoever scrolled up to
        // read keeps their place.
        auto *sb = ui->textEditRX->verticalScrollBar();
        bool const atBottom = sb->value() >= sb->maximum();
        QTextCursor c(b);
        c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        c.removeSelectedText();
        text = text.toHtmlEscaped();
        text = text.replace("\n", "<br/>");
        text = text.replace("  ", "&nbsp;&nbsp;");
        // the header writeMessageTextToUI writes, unchanged
        c.insertHtml(QString("%1 - %2 - (%3) - %4")
                         .arg(JS8::Submode::indicator(submode))
                         .arg(date.time().toString())
                         .arg(shownFreq)
                         .arg(text));
        highlightBlock(c.block(), m_config.rx_text_font(),
                       m_config.color_rx_foreground(), QColor(Qt::transparent));
        if (atBottom) {
            sb->setValue(sb->maximum());
            // the range is final only after layout (cf. restoreActivity)
            QTimer::singleShot(0, this, [this]() {
                auto *s = ui->textEditRX->verticalScrollBar();
                s->setValue(s->maximum());
            });
        }
        return true;
    }
    return false;
}
#endif

bool UI_Constructor::isMessageQueuedForTransmit() {
    return m_transmitting || m_txFrameCount > 0;
}

bool UI_Constructor::isInDecodeDelayThreshold(int ms) {
    if (!m_lastTxStopTime.isValid() || m_lastTxStopTime.isNull()) {
        return false;
    }

    return m_lastTxStopTime.msecsTo(DriftingDateTime::currentDateTimeUtc()) <
           ms;
}

void UI_Constructor::prependMessageText(QString text) {
    // don't add message text if we already have a transmission queued...
    if (isMessageQueuedForTransmit()) {
        return;
    }

    auto c = QTextCursor(ui->extFreeTextMsgEdit->textCursor());
    c.movePosition(QTextCursor::Start);
    c.insertText(text);
}

void UI_Constructor::addMessageText(QString text, bool clear,
                                    bool selectFirstPlaceholder) {
    // don't add message text if we already have a transmission queued...
    if (isMessageQueuedForTransmit()) {
        return;
    }

    if (clear) {
        ui->extFreeTextMsgEdit->clear();
    }

    QTextCursor c = ui->extFreeTextMsgEdit->textCursor();
    if (c.hasSelection()) {
        c.removeSelectedText();
    }

    int pos = c.position();
    c.movePosition(QTextCursor::PreviousCharacter, QTextCursor::KeepAnchor);

    bool isSpace =
        c.selectedText().isEmpty() || c.selectedText().at(0).isSpace();
    c.clearSelection();

    c.setPosition(pos);

    if (!isSpace) {
        c.insertText(" ");
    }

    c.insertText(text);

    if (selectFirstPlaceholder) {
        auto match = QRegularExpression("(\\[[^\\]]+\\])")
                         .match(ui->extFreeTextMsgEdit->toPlainText());
        if (match.hasMatch()) {
            c.setPosition(match.capturedStart());
            c.setPosition(match.capturedEnd(), QTextCursor::KeepAnchor);
            ui->extFreeTextMsgEdit->setTextCursor(c);
        }
    }

    ui->extFreeTextMsgEdit->setFocus();
}

// [opsec 2026-09-27] The confirmation dialog, extracted so there is ONE
// of it. Two callers now: confirmThenEnqueueMessage() below, and the ARQ
// capability answer, which on Yes must run its own direct-TX path rather
// than join the message queue. Defaulting to No and self-destructing on
// the timeout are unchanged -- an unattended station answers nothing.
// [confirmcoalesce 2026-09-28, operator ruling] ONE box, gaining
// entries while it is open, instead of one box per reply.
//
// MEASURED, across every diagnostic log on this machine: directed
// messages addressed to us arrive in the same second 1 at a time on
// 5357 occasions, 2 to 4 on 276, 5 to 9 on 96, and 10 to 13 on 9. The
// worst seen is thirteen. Each one that draws a reply used to raise
// its own box with its own countdown, stacked on the last.
//
// The countdown runs to the EARLIEST deadline pending, and every
// deadline is derived from constants that already exist rather than
// chosen: an ordinary autoreply has no protocol deadline and keeps its
// 90 s, a capability answer gets the asker's reply window for the
// speed it arrived at, an incoming transfer gets the sender's whole
// retry budget. On expiry EVERYTHING listed is declined and the box
// closes (operator, 2026-09-28: "i think it's reasonable to lose that
// transfer" -- so no partial-expiry bookkeeping).
void UI_Constructor::confirmThenRun(int timeoutSeconds, ConfirmKind kind,
                                    QString const &line, Callback onYes,
                                    Callback onNo, QString const &owner) {
    // [nosuppress 2026-09-29, operator ruling] There is NO "stop asking
    // until the operator shows up" rule any more. 494.1 added one and
    // justified it as preventing the pile-up; that justification was
    // wrong. The COALESCING prevents the pile-up, completely -- without
    // suppression you get one box at a time, which is exactly what the
    // inherited code did. So suppression bought nothing and cost a lot:
    // it answered no to questions that were never shown, and after
    // 494.10 that meant tearing down incoming transfers from ANY
    // station, with no time limit, until a key or mouse press.
    // LEGACY, which this restores: every reply raises its own box, every
    // time, 90 s, default No; a timeout declines that one reply and
    // nothing else, and the next reply asks again whether or not anyone
    // is there. Predictability beats cleverness.
    qint64 const deadline = QDateTime::currentMSecsSinceEpoch()
                          + qint64(timeoutSeconds) * 1000;
    m_pendingConfirms.append(
        PendingConfirm{kind, line, deadline, onYes, onNo, owner});

    if (!m_confirmBox) {
        auto *m = new SelfDestructMessageBox(
            timeoutSeconds, "Autoreply Confirmation Required", QString(),
            QMessageBox::Question, QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No, false, this);
        // [#212 2026-09-28] NEVER steal focus. Root-caused 2026-09-03:
        // a dialog that raised and activated itself during an ARQ
        // receive took the keyboard from another application and the
        // operator's keystrokes were transmitted ("IT NEE" aired at
        // 22:42:06). This box appears unbidden, so it announces itself
        // and does not grab.
        m->setAttribute(Qt::WA_ShowWithoutActivating, true);
        m->setWindowModality(Qt::NonModal);
        m_confirmBox = m;
        connect(m, &SelfDestructMessageBox::finished, this, [this, m](int) {
            m->deleteLater();
            resolveConfirmBox(m->result() == QMessageBox::Yes);
        });
        refreshConfirmBox();
        m->show();
        QApplication::alert(this, 0);   // attention flash, not focus
        return;
    }
    refreshConfirmBox();
}

// [confirmcoalesce] Render the pending list and pull the countdown in.
void UI_Constructor::refreshConfirmBox() {
    if (!m_confirmBox) return;
    struct Group { ConfirmKind kind; char const *heading; };
    static Group const groups[] = {
        {ConfirmKind::Autoreply, "Transmissions queued for autoreply:"},
        {ConfirmKind::Capability, "Capability answers:"},
        {ConfirmKind::IncomingTransfer,
         "Incoming transfers awaiting acceptance:"},
    };
    // Cap the rendered list so a busy band cannot grow the box past the
    // screen; the measured worst case is thirteen at once.
    int const kMaxShown = 8;
    int shown = 0, hidden = 0;
    QString body;
    for (auto const &g : groups) {
        QStringList lines;
        for (auto const &p : m_pendingConfirms) {
            if (p.kind != g.kind) continue;
            if (shown < kMaxShown) { lines << "  " + p.line; ++shown; }
            else ++hidden;
        }
        if (lines.isEmpty()) continue;
        if (!body.isEmpty()) body += QStringLiteral("\n");
        body += QString::fromLatin1(g.heading) + "\n"
              + lines.join(QStringLiteral("\n")) + "\n";
    }
    if (hidden > 0)
        body += QStringLiteral("\n  ...and %1 more\n").arg(hidden);
    body += QStringLiteral("\nAllow these?");
    m_confirmBox->setText(body);

    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    qint64 earliest = -1;
    for (auto const &p : m_pendingConfirms)
        if (earliest < 0 || p.deadlineMs < earliest) earliest = p.deadlineMs;
    if (earliest > 0)
        m_confirmBox->shortenTimeout(
            qMax(1, int((earliest - now + 999) / 1000)));
}

// [autoreplynudge 2026-09-28, operator ruling] With auto-reply off this
// station answers no capability interrogation and acknowledges no
// inbound text transfer, so both fail. That is deliberate. What was
// missing is that the operator never learned it, and the far station
// gave up for a reason only visible in a log.
//
// NOT TIMED and NOT MODAL on purpose: the transfer this refers to has
// ALREADY failed, so there is nothing to race. The goal is that the
// NEXT attempt succeeds (operator, 2026-09-28). Fire and forget.
//
// ONCE PER SESSION, and "Don't ask again" persists for ever. The new
// key lives under its own Ss group; no existing key changes shape.
void UI_Constructor::offerAutoreplyEnable(QString const &peer,
                                          QString const &headline) {
    if (m_autoreplyNudgeShown || m_autoreplyNudgeBox) {
        qCWarning(mainwindow_js8)
            << "[CONFIRM] autoreply prompt already shown this session";
        return;
    }
    if (m_settings->value("SsAutoreplyNudge/DontAskAgain", false).toBool()) {
        qCWarning(mainwindow_js8)
            << "[CONFIRM] autoreply prompt suppressed: don't-ask-again set";
        return;
    }
    m_autoreplyNudgeShown = true;
    qCWarning(mainwindow_js8) << "[CONFIRM] autoreply prompt:" << headline;

    auto *box = new QMessageBox(this);
    box->setWindowTitle(QStringLiteral("Auto-reply is off"));
    // [autoreplynudge 2026-09-28] The headline is passed in whole,
    // because the two cases know different things. A QUERY ARQ? only
    // SUGGESTS what is coming -- all three transfer kinds send the same
    // query, and a human can send it by hand -- so that case hedges. An
    // inbound text transfer is not a guess: the chunks are arriving.
    box->setText(
        QStringLiteral(
            "%1\n\n"
            "Auto-reply is turned off, so this station did not answer "
            "and the attempt did not complete.\n\n"
            "Enable auto-reply so the next attempt can succeed?")
            .arg(headline));
    box->setIcon(QMessageBox::Question);
    // [autoreplynudge 2026-09-28, operator ruling] Two ways to say yes.
    // The toggle itself is NOT persisted -- legacy behaviour: every
    // session starts from the "Turn autoreply on at startup" checkbox in
    // Settings -- so a plain Yes fixes today and the same prompt returns
    // tomorrow. The second button writes that checkbox, which is the
    // setting this prompt is really about, instead of leaving the
    // operator to go hunting for it.
    // [yesorder 2026-09-28, operator] ALL THREE share ONE role on
    // purpose. QMessageBox lays buttons out by ROLE using the platform's
    // own convention, so Accept and Reject roles come out in a different
    // left-to-right order on Windows, macOS and Linux. Buttons in the
    // SAME role group keep the order they were added in, everywhere.
    // Escape and the default are set explicitly, because ActionRole
    // gives neither for free.
    auto *sessionBtn = box->addButton(tr("Yes, for this session only"),
                                      QMessageBox::ActionRole);
    auto *alwaysBtn =
        box->addButton(tr("Yes, for every session (recommended)"),
                       QMessageBox::ActionRole);
    auto *noBtn = box->addButton(tr("No"), QMessageBox::ActionRole);
    QString const yesTip = QStringLiteral(
        "'Yes, for every session' is recommended.\n"
        "('Session' means: 'From program startup until you exit "
        "the program')");
    sessionBtn->setToolTip(yesTip);
    alwaysBtn->setToolTip(yesTip);
    box->setDefaultButton(noBtn);
    box->setEscapeButton(noBtn);
    auto *never = new QCheckBox(QStringLiteral("Don't ask again"), box);
    box->setCheckBox(never);
    box->setWindowModality(Qt::NonModal);
    box->setAttribute(Qt::WA_DeleteOnClose);
    // [#212] Unbidden, and it fires in the very window the focus-theft
    // capture came from. Announce, do not grab.
    box->setAttribute(Qt::WA_ShowWithoutActivating, true);
    QString const key = peer.toUpper();
    QPointer<UI_Constructor> const self(this);
    connect(box, &QMessageBox::finished, this,
            [self, box, never, sessionBtn, alwaysBtn, key](int) {
        if (!self) return;
        if (never->isChecked())
            self->m_settings->setValue("SsAutoreplyNudge/DontAskAgain", true);
        auto const *clicked = box->clickedButton();
        if (clicked != sessionBtn && clicked != alwaysBtn)
            return;
        self->ui->actionModeAutoreply->setChecked(true);
        // [acceptonce 2026-09-29, operator ruling] The wider yes answers
        // the narrower question. This prompt already names the station,
        // so a yes is recorded as accepting that station's transfer and
        // the acceptance box is never raised for it. Field 2026-09-29:
        // yes at 04:03:26Z, then the acceptance question at ~04:04Z and
        // the acknowledgement held at 04:04:31Z -- the operator was
        // asked twice for one transfer and it died at 1 of 3.
        // Nothing new is stored: this fills in the SAME record the
        // second question would have filled in.
        if (!key.isEmpty()) {
            self->m_rxAcceptState.insert(key, RxAccept::Accepted);
            qCWarning(mainwindow_js8)
                << "[CONFIRM] enable-yes also accepts transfer from" << key;
        }
        if (clicked == alwaysBtn) {
            self->m_config.set_autoreply_on_at_startup(true);
            qCWarning(mainwindow_js8)
                << "[CONFIRM] operator enabled auto-reply for EVERY session"
                << "(startup setting written)";
        } else {
            qCWarning(mainwindow_js8)
                << "[CONFIRM] operator enabled auto-reply for this session";
        }
    });
    m_autoreplyNudgeBox = box;
    box->show();
    // [#212 CORRECTION 2026-09-28] raise() is NOT the focus thief --
    // activateWindow() is. The filed remedy said show-without-
    // activating plus a flash and never said to drop raise(); dropping
    // it put this prompt BEHIND the main window, where the operator
    // never saw it (field, 18:08:23Z: the session reached Receiving,
    // the acknowledgement was suppressed as designed, and no prompt
    // was visible). Stack it on top, do not take the keyboard.
    box->raise();
    QApplication::alert(this, 0);
}

// [confirmcoalesce] Yes runs every pending action. No and the timeout
// run none -- the timed box clicks its default, which is No -- and both
// suppress further boxes until the operator shows presence.
// [acceptwithdraw 2026-09-29] The thing a question asked about is gone,
// so the question goes with it -- NEITHER callback runs, because "moot"
// is not "refused". Without this the box stayed up after its transfer
// ended (operator Halt is the easy way in), the operator answered it,
// and the answer was recorded against a station with nothing in flight
// -- where nothing ever cleared it again, because the event that clears
// it is the end of a transfer and that had already happened. Every
// later transfer from that station was then refused in silence.
void UI_Constructor::withdrawConfirm(ConfirmKind const kind,
                                     QString const &owner) {
    if (owner.isEmpty()) return;
    int const before = m_pendingConfirms.size();
    m_pendingConfirms.removeIf([kind, &owner](PendingConfirm const &p) {
        return p.kind == kind &&
               p.owner.compare(owner, Qt::CaseInsensitive) == 0;
    });
    if (m_pendingConfirms.size() == before) return;
    qCWarning(mainwindow_js8)
        << "[CONFIRM] withdrawn (no longer applies):" << owner;
    if (!m_confirmBox) return;
    if (m_pendingConfirms.isEmpty()) {
        // Nothing left to ask. Closing runs resolveConfirmBox with an
        // empty list, which is why that function returns early instead
        // of treating an empty close as a decline.
        m_confirmBox->close();
        return;
    }
    refreshConfirmBox();
}

void UI_Constructor::resolveConfirmBox(bool const accepted) {
    auto const pending = m_pendingConfirms;
    m_pendingConfirms.clear();
    m_confirmBox = nullptr;
    // [acceptwithdraw 2026-09-29] An empty box was not declined -- it
    // was emptied by withdrawal and closed. Nothing to run, and NOT a
    // reason to suppress the next one.
    if (pending.isEmpty()) return;
    if (accepted) {
        for (auto const &p : pending)
            if (p.onYes) p.onYes();
        return;
    }
    // [acceptonce 2026-09-29] No and the timeout still run no ACTION --
    // that is unchanged. What they now do is let the asker record that
    // the question was answered, so it is not put again.
    for (auto const &p : pending)
        if (p.onNo) p.onNo();
    // [nosuppress 2026-09-29, operator ruling] Nothing is suppressed
    // afterwards. The next question asks again, as the inherited code
    // always did.
    qCWarning(mainwindow_js8)
        << "[CONFIRM] declined" << pending.size() << "pending";
}

void UI_Constructor::confirmThenEnqueueMessage(int timeout, int priority,
                                               QString message, int offset,
                                               Callback c, bool autoReply) {
    QPointer<UI_Constructor> const self(this);
    confirmThenRun(timeout, ConfirmKind::Autoreply, message,
                   [self, priority, message, offset, c, autoReply]() {
                       if (!self) return;
                       self->enqueueMessage(priority, message, offset, c,
                                            autoReply);
                   });
}

void UI_Constructor::enqueueMessage(int priority, QString message, int offset,
                                    Callback c, bool autoReply) {
    m_txMessageQueue.enqueue(
        PrioritizedMessage{DriftingDateTime::currentDateTimeUtc(), priority,
                           message, offset, c, autoReply});
    // Show the path NOW. Waiting for frames to be built meant nothing
    // appeared until the next transmit cycle -- the operator issued a
    // call and the map stayed blank (2026-08-22: "no red line ...
    // originally zero at cmd generation time").
    // Auto-replies are excluded by PROVENANCE, not text shape: our own
    // answer relayed back along someone's path ("K8IMT>WD4KAV HEARING
    // ...") is indistinguishable by text from an attempt we initiated
    // (operator, 2026-08-27: "a better test, like the sender is us").
    if (autoReply) {
        qCWarning(mainwindow_js8) << "[ATTEMPT] auto-reply, no line:"
                                  << message.left(40);
    } else {
        noteAttemptFromText(message, 0);
    }
}

// [attemptviz] See the header. Parses an outgoing message into a relay
// chain and hands it to the map.
void UI_Constructor::noteAttemptFromText(QString const &text, int txFrames) {
    if (!m_spotMapWindow)
        return;
    // The chain arrives spaced out -- "N6GRG> KG4UHM/6 SNR?" -- so
    // close the gap around the marker before taking the first token,
    // or the destination is dropped.
    QString trimmed =
        text.trimmed().replace(QStringLiteral("> "), QStringLiteral(">"));
    // [#178 family] STRIP OUR OWN PREFIX FIRST. By the time the API
    // path reaches this hook the message reads "WM8Q: KD2M SNR?", and
    // the ':' gate below -- meant for autoreply-formatted text --
    // rejected every python-driven attempt: no red line, ever, on the
    // executor path. Caught by [ATTEMPT] gated logging on its first
    // run, 2026-08-26. Same bug family as the QUERY CALL capture:
    // an anchored parse meeting a self-prefixed message.
    static QRegularExpression const kSelfPrefix{
        QStringLiteral(R"(^[A-Z0-9/]+:\s*)")};
    if (auto const pm = kSelfPrefix.match(trimmed); pm.hasMatch())
        trimmed = trimmed.mid(pm.capturedLength()).trimmed();
    // ONLY questions: an attempt is something we are waiting on an
    // answer for, which is what the countdown means. Our own
    // autoreplies ("KG7RXU YES -24 (36M)") are directed at a callsign
    // too, and without this they painted a countdown to a station we
    // were not calling.
    QString const first = trimmed.section(' ', 0, 0);
    // A QUESTION, or a RELAY CHAIN. Questions are things we wait on an
    // answer for. A relay is worth the same treatment whatever its
    // payload -- the operator built a path by hand and wants to watch
    // it run, even open-loop with no reply expected (operator,
    // 2026-08-22). Our own autoreplies are directed at a callsign but
    // are neither: they carry no '?' and no '>', which is what keeps
    // them from painting a countdown to a station we are not calling.
    if (!trimmed.contains('?') && !first.contains('>')) {
        qCWarning(mainwindow_js8) << "[ATTEMPT] not a question/chain:"
                                  << trimmed.left(40);
        return;
    }
    if (first.isEmpty() || first.startsWith('@') || first.contains(':')) {
        qCWarning(mainwindow_js8) << "[ATTEMPT] gated (group/prefix):"
                                  << trimmed.left(40);
        return;
    }
    // [meshonly 2026-08-26] MESH ACTIONS ONLY (operator: "be sure
    // those lines don't show during non-mesh network actions"). A
    // human QSO question -- "HW CPY?", free text ending in '?' -- is
    // directed at a callsign and passes every gate above, but it is
    // conversation, not reaching. The red/green layer narrates the
    // MESH: reaching queries and relay chains. Anything else directed
    // at a single station must open with a reaching command.
    if (!first.contains('>')) {
        QString const rest = trimmed.section(' ', 1).trimmed().toUpper();
        static QStringList const kMesh = {
            QStringLiteral("SNR?"), QStringLiteral("GRID?"),
            QStringLiteral("HEARING?"), QStringLiteral("QUERY"),
            QStringLiteral("STATUS?"), QStringLiteral("INFO?")};
        bool mesh = false;
        for (QString const &m : kMesh)
            if (rest.startsWith(m)) { mesh = true; break; }
        if (!mesh) {
            qCWarning(mainwindow_js8)
                << "[ATTEMPT] non-mesh question, no line:"
                << trimmed.left(40);
            return;
        }
    }
    QStringList const chain = first.split('>', Qt::SkipEmptyParts);
    if (chain.isEmpty() || chain.first().startsWith('@'))
        return;
    // EVERY HOP MUST BE A CALLSIGN. The leading token was taken on
    // faith, so any free text carrying a '?' registered as an attempt:
    // typing "WHAT'S ...?" created a path to a station named "WHAT'S"
    // and, because a new attempt supersedes outstanding ones, wiped
    // the real relay line that was running (operator's own typing,
    // 2026-08-22 -- caught in the ATTEMPTS dump, which is what that
    // dump is for).
    for (QString const &hop : chain)
        if (!Radio::is_callsign(hop))
            return;
    // [manualask] Arm the deadline-keeper for a HAND-SENT relay ask:
    // chain sends at TX frame-build time (txFrames > 0 = the real
    // transmission, once per send) while the executor is idle (its
    // own asks carry their own verdicts). Success clears via the
    // *DE* journal; expiry journals the failed ask
    // (processCommandActivity sweep).
    if (txFrames > 0 && chain.size() >= 2 && !m_reach.active)
        m_manualAsks.append(
            {chain.first(),
             DriftingDateTime::currentMSecsSinceEpoch()});
    // SLOT MODEL (2026-08-26, replacing the 2026-08-22 figures which
    // carried ALL.TXT's one-period stamp bias): a responder keys at
    // our TX-end boundary, so the reply slot closes ~one period after
    // TX-end; each relay hop adds its ~3-frame forward. This timeout
    // is only the BACKSTOP -- the executor clears the line the moment
    // it declares a verdict via TX.ATTEMPT_DONE; this catches manual
    // sends with no executor watching.
    int const frames = txFrames > 0 ? txFrames : 2;
    int const txSecs = frames * qMax(1, m_TRperiod);
    // Plus a margin. 70 + 60/hop is the EXPECTED reply instant, so
    // half the time the answer lands after it -- and a path that
    // vanishes while we are still legitimately waiting is the wrong
    // way to be wrong (operator, 2026-08-22: "dashed line disappeared
    // way too soon"). Two periods covers ordinary slip without
    // leaving stale paths lying around.
    // FOUR periods. Two was still ~17 s short of how long we actually
    // wait in practice (operator saw it vanish early twice). The
    // expected-reply figure is a median, so the tail past it is half
    // of all replies; the margin has to cover that tail, not just
    // rounding.
    int const period = qMax(1, m_TRperiod);
    // [operator 2026-08-29] RELAY-STYLE PATHS (any chain) last the
    // move's whole possible life: the 16-period abandon time from
    // TX end -- the same figure the executor's COST line names. The
    // executor still erases the line the moment it declares a
    // verdict; this backstop only matters for manual relay sends
    // with no executor watching, and those wait the full window too.
    int const waitSecs =
        chain.size() > 1
            ? txSecs + 16 * period
            : txSecs + 2 * period + 6;
    qCWarning(mainwindow_js8) << "[ATTEMPT] noted:" << chain.join(">")
                              << "wait" << waitSecs;
    // [firstline 2026-08-30] Gate on the OWNER's mode flag, here at
    // the call site. The map's derived copy is false during move 1
    // (reachStart transmits synchronously, the map is notified
    // after), so gating inside the map dropped the first red line --
    // the direct "T SNR?" call never drew (operator caught it).
    if (m_autoRouteActive)
        m_spotMapWindow->noteAttempt(chain, waitSecs);
}

void UI_Constructor::resetMessage() {
    resetMessageUI();
    resetMessageTransmitQueue();
}

void UI_Constructor::resetMessageUI() {
    m_nextFreeTextMsg.clear();
    ui->extFreeTextMsgEdit->clear();
    ui->extFreeTextMsgEdit->setReadOnly(false);
    // [QUEUE PROVENANCE 2026-06-10 build 247] Edit-box is being
    // cleared canonically; drop the stale snapshot so it can't ghost-
    // match if the operator types the same text by coincidence later.
    m_lastQueueInjectedText.clear();
    m_lastQueueInjectedAutoReply = false;
#ifdef JS8_ENABLE_JTTY
    // [TODO #314] a latched "Directed to" puts the address back
    if (ui->queryButton->isChecked()) m_jttyLatchRefill = true;
#endif

    update_dynamic_property(ui->extFreeTextMsgEdit, "transmitting", false);

    if (ui->startTxButton->isChecked()) {
        qWarning() << "[TX-CAUSE] resetMessageUI unchecking Send"
                   << "(will fire the mechanical stop)";
        ui->startTxButton->setChecked(false);
    }
}

bool UI_Constructor::ensureCallsignSet(bool alert) {
    if (m_config.my_callsign().trimmed().isEmpty()) {
        if (alert)
            JS8MessageBox::warning_message(
                this, tr("Please enter your callsign in the settings."));
        openSettings();
        return false;
    }

    if (m_config.my_grid().trimmed().isEmpty()) {
        if (alert)
            JS8MessageBox::warning_message(
                this, tr("Please enter your grid locator in the settings."));
        openSettings();
        return false;
    }

    return true;
}

bool UI_Constructor::ensureKeyNotStuck(QString const &text) {
    // be annoying and drop messages with all the same character to reduce
    // spam...
    if (text.length() > 5 &&
        QString(text).replace(text.at(0), "").trimmed().isEmpty()) {
        return false;
    }

    return true;
}

bool UI_Constructor::ensureNotIdle() {
    if (!m_config.watchdog()) {
        return true;
    }

    if (m_idleMinutes < m_config.watchdog()) {
        return true;
    }

    tx_watchdog(true); // disable transmit and auto replies
    return false;
}

bool UI_Constructor::ensureCanTransmit() {
    return ui->monitorTxButton->isChecked();
}

// [#327 item 5] why TX is off, for a refusal: the hold's reason when a
// remote command holds TX, else the operator's own switch
QString UI_Constructor::txOffReason() const {
    return m_txDisabledRemote ? tr("TX disabled by %1").arg(m_txHoldReason)
                              : tr("TX is not enabled");
}

// [#327 item 5, operator 2026-10-29] a refused click says why: the status
// bar, and a box that closes itself (the status bar line alone was missed
// in the live test); kTxRefusedBoxS = 5 s, chosen. One box at a time.
// Non-modal and never activating (#212: a box that grabs focus during a
// receive puts the operator's keystrokes on the air).
void UI_Constructor::showTxRefused(QString const &what, QString const &why) {
    showStatusMessage(QStringLiteral("%1: %2").arg(what, why));
    if (m_txRefusedBox) {
        m_txRefusedBox->setWindowTitle(what);
        m_txRefusedBox->setText(why);
        return;
    }
    constexpr int kTxRefusedBoxS = 5;
    auto *m = new SelfDestructMessageBox(kTxRefusedBoxS, what, why,
                                         QMessageBox::Information,
                                         QMessageBox::Ok, QMessageBox::Ok,
                                         false, this);
    m->setAttribute(Qt::WA_ShowWithoutActivating, true);
    m->setWindowModality(Qt::NonModal);
    connect(m, &SelfDestructMessageBox::finished, m, &QObject::deleteLater);
    m_txRefusedBox = m;
    m->show();
}

bool UI_Constructor::ensureCreateMessageReady(const QString &text) {
    if (text.isEmpty()) {
        return false;
    }

#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-15] a MSG at JTTY speed must fit one JTTY message.
    // Refused before anything is queued, so only the Send button is
    // released -- signal-blocked, because its "unchecked" handler runs
    // resetMessage(), which would erase the text the operator is to edit.
    if (!ensureFitsJttySpeed(text)) {
        QSignalBlocker const block(ui->startTxButton);
        ui->startTxButton->setChecked(false);
        return false;
    }
#endif

    // [BUILD 353 haltwrap] Pre-flight failures are AUTOMATIC error
    // paths, not operator gestures — mechanical stop only, never
    // haltAll (an idle-watchdog block during an auto-ACK keyup must
    // not destroy a half-assembled receive session).
    if (!ensureCanTransmit()) {
        // [#327 item 5, operator 2026-10-28] say why instead of only
        // emptying the box: the hold's reason when a remote command
        // holds TX, else the operator's own switch. Status bar, 5 s.
        QString const why = txOffReason();
        qWarning() << "[TX-CAUSE] send refused:" << why;
        showStatusMessage(tr("Send refused: %1").arg(why));
        stopTxMechanical();
        return false;
    }

    if (!ensureCallsignSet()) {
        stopTxMechanical();
        return false;
    }

    if (!ensureNotIdle()) {
        stopTxMechanical();
        return false;
    }

    if (!ensureKeyNotStuck(text)) {
        stopTxMechanical();

        ui->monitorButton->setChecked(false);
        ui->monitorTxButton->setChecked(false);
        on_monitorButton_clicked(false);
        on_monitorTxButton_toggled(false);

        foreach (auto obj, this->children()) {
            if (obj->isWidgetType()) {
                auto wid = qobject_cast<QWidget *>(obj);
                wid->setEnabled(false);
            }
        }

        return false;
    }

    return true;
}

QString UI_Constructor::createMessage(QString const &text,
                                      bool *pDisableTypeahead) {
    return createMessageTransmitQueue(
        replaceMacros(text, buildMacroValues(), false), true, false,
        pDisableTypeahead);
}

QString UI_Constructor::appendMessage(QString const &text, bool isData,
                                      bool *pDisableTypeahead) {
    return createMessageTransmitQueue(
        replaceMacros(text, buildMacroValues(), false), false, isData,
        pDisableTypeahead);
}

// [TODO #107] Append one chunk's raw binary frames to m_txFrameQueue.
// Each 8-byte slice becomes a 12-char alphabet72 container (lossless
// pack72bits domain, harness-verified) flagged Data|NativeBinary — the
// FT2 TX branch turns the flag into wire bit 75. Before appending,
// OR JS8CallLast into the current queue TAIL (the marker's final text
// frame): prepareNextMessageFrame only ORs Last when the queue
// empties, which would now be the last BINARY frame — and the
// receiver's text-buffer machinery needs the marker's directed
// message CLOSED promptly (Last), not after the 60 s force-Last.
// (TX-side JS8CallLast audit 2026-07-18: the only readers are the
// bit-writer, the queue-final OR, and typeahead cosmetics — a
// mid-queue Last is not terminal; continuation is purely
// shouldContinue.)
// [BUILD 344 binMarker] Queue ONE binary marker frame (9 wire bytes
// from NativeBinary::frameToBytes). No-op on empty — markerless
// bursts pass an empty QByteArray.
void UI_Constructor::injectNativeMarkerFrame(QByteArray const &frame9) {
    if (frame9.size() != 9) return;
    if (!m_txFrameQueue.isEmpty()) {
        m_txFrameQueue.last().second |= Varicode::JS8CallLast;
    }
    auto const f = NativeBinary::frameFromBytes(frame9);
    m_txFrameQueue.append(
        {Varicode::pack72bits(f.value, f.rem),
         Varicode::JS8CallData | Varicode::JS8CallNativeBinary});
    ++m_txFrameCount;
    qWarning() << "[V3-TX] injected binary marker frame:"
               << "queueDepth=" << m_txFrameQueue.size();
}

void UI_Constructor::injectNativeBinaryFrames(int const chunkId,
                                              QByteArray const &chunkBytes) {
    if (!m_txFrameQueue.isEmpty()) {
        m_txFrameQueue.last().second |= Varicode::JS8CallLast;
    }
    int const frames =
        (chunkBytes.size() + NativeBinary::FRAME_PAYLOAD_BYTES - 1) /
        NativeBinary::FRAME_PAYLOAD_BYTES;
    for (int seq = 0; seq < frames; ++seq) {
        auto const f = NativeBinary::encodeFrame(
            seq, chunkId,
            chunkBytes.mid(seq * NativeBinary::FRAME_PAYLOAD_BYTES,
                           NativeBinary::FRAME_PAYLOAD_BYTES));
        m_txFrameQueue.append(
            {Varicode::pack72bits(f.value, f.rem),
             Varicode::JS8CallData | Varicode::JS8CallNativeBinary});
        ++m_txFrameCount;
    }
    qWarning() << "[V3-TX] injected" << frames << "binary frames:"
               << "chunkId=" << chunkId
               << "bytes=" << chunkBytes.size()
               << "queueDepth=" << m_txFrameQueue.size();
}

// [TODO #107 Phase 1 DEBUG — REMOVE BEFORE PUSH] Bench rig: transmit
// one full V3 chunk (marker + 8 binary frames, fixed byte pattern) so
// the old-fleet politeness proof and the new-RX bring-up have a
// deterministic source. Sequence matters: the MARKER frames are built
// by prepareNextMessageFrame's typeahead branch (from the box text),
// so the m_nativeBinaryTxActive queue-guard arms only AFTER that
// first call — then the binary frames are injected behind the
// remaining marker frames.
void UI_Constructor::debugSendNativeTestChunk() {
    if (m_nSubMode != Varicode::JS8CallFT2) {
        qWarning() << "[V3-TX] debug chunk: Subspace mode required";
        return;
    }
    if (m_transmitting || m_txFrameCount > 0) {
        qWarning() << "[V3-TX] debug chunk: TX busy";
        return;
    }
    QByteArray chunk(NativeBinary::DEFAULT_CHUNK_BYTES, '\0');
    for (int i = 0; i < chunk.size(); ++i)
        chunk[i] = static_cast<char>(i * 37 + 11);  // fixed test pattern
    quint16 const pcrc = NativeBinary::payloadCrc16(chunk);

    QString peer = ChunkedArq::effectivePeer(callsignSelected(), QString());
    if (peer.isEmpty()) peer = QStringLiteral("TEST");
    QString const marker = ChunkedArq::encodeChunkedData(
        m_config.my_callsign(), peer,
        NativeBinary::composeMarkerBody(true, chunk.size(), pcrc),
        /*msgId=*/98, /*chunkId=*/1, /*total=*/1);

    m_nativeBinaryTxActive = false;  // allow the marker build below
    addMessageText(marker, /*clear=*/true);
    {
        QSignalBlocker const block(ui->startTxButton);
        ui->startTxButton->setChecked(true);
    }
    if (!prepareNextMessageFrame()) {  // builds marker frames, pops #1
        qWarning() << "[V3-TX] debug chunk: marker frame build failed";
        return;
    }
    injectNativeBinaryFrames(/*chunkId=*/1, chunk);
    m_nativeBinaryTxActive = true;   // guard the queued binary frames
    if (!m_auto) {
        auto_tx_mode(true);
    }
    qWarning() << "[V3-TX] debug chunk armed: peer=" << peer
               << "pcrc=" << Qt::hex << pcrc;
    // Debug rig only: release the guard after the queue must have
    // drained (10 frames x 3.75 s << 90 s).
    QPointer<UI_Constructor> const self(this);
    QTimer::singleShot(90000, this, [self]() {
        if (self) self->m_nativeBinaryTxActive = false;
    });
}

// [TODO #107 Phase 2 DEBUG — REMOVE BEFORE PUSH] Burst experiment:
// pre-generate 8 back-to-back encoded binary frames as ONE composite
// waveform and play it under a single PTT via the Modulator full-frame
// override (Visible Hail mechanism). The receiver's decode count of
// the 8 frames is the level-4 go/no-go datum. ~20.2 s of continuous
// audio — also probes the PTT/waveform-completion machinery beyond
// the hail's proven 8.5 s.
void UI_Constructor::debugSendNativeBurstChunk() {
    if (m_nSubMode != Varicode::JS8CallFT2) {
        qWarning() << "[V3-TX] burst: Subspace mode required";
        return;
    }
    if (m_transmitting || m_txFrameCount > 0) {
        qWarning() << "[V3-TX] burst: TX busy";
        return;
    }
    QByteArray chunk(NativeBinary::DEFAULT_CHUNK_BYTES, '\0');
    for (int i = 0; i < chunk.size(); ++i)
        chunk[i] = static_cast<char>(i * 29 + 3);  // distinct pattern

    float const f0 = static_cast<float>(freq() + m_XIT);
    QVector<float> composite;
    composite.reserve(8 * FT2_NWAVE);
    std::vector<float> tmp(FT2_NWAVE);
    std::array<int, FT2_NUM_SYMBOLS> tones{};
    for (int seq = 0; seq < 8; ++seq) {
        auto const f = NativeBinary::encodeFrame(
            seq, /*chunkId=*/2, chunk.mid(seq * 8, 8));
        std::int8_t msgbits77[77] = {};
        for (int i = 0; i < 64; ++i)
            msgbits77[i] = (f.value >> (63 - i)) & 1;
        for (int i = 0; i < 8; ++i)
            msgbits77[64 + i] = (f.rem >> (7 - i)) & 1;
        msgbits77[74] = 1;  // Data
        msgbits77[75] = 1;  // NativeBinary
        ft2_encode_from_bits_c(msgbits77, tones.data());
        ft2_gen_wave_c(tones.data(), FT2_NUM_SYMBOLS, FT2_TX_NSPS,
                       48000.0f, f0, tmp.data(), FT2_NWAVE);
        composite.append(QVector<float>(tmp.begin(), tmp.end()));
    }
    m_v3BurstWave = std::move(composite);
    m_v3BurstPending = true;

    // Arm one normal binary-frame TX cycle; the override replaces its
    // waveform with the composite at Modulator start.
    auto const carrier = NativeBinary::encodeFrame(0, 2, chunk.left(8));
    m_nativeBinaryTxActive = false;
    m_txFrameQueue.append(
        {Varicode::pack72bits(carrier.value, carrier.rem),
         Varicode::JS8CallData | Varicode::JS8CallNativeBinary});
    ++m_txFrameCount;
    {
        QSignalBlocker const block(ui->startTxButton);
        ui->startTxButton->setChecked(true);
    }
    if (!prepareNextMessageFrame()) {
        qWarning() << "[V3-TX] burst: carrier frame prep failed";
        m_v3BurstPending = false;
        m_v3BurstWave.clear();
        return;
    }
    m_nativeBinaryTxActive = true;
    if (!m_auto) {
        auto_tx_mode(true);
    }
    qWarning() << "[V3-TX] burst armed: 8 frames, chunkId=2, f0=" << f0;
    QPointer<UI_Constructor> const self(this);
    QTimer::singleShot(90000, this, [self]() {
        if (self) self->m_nativeBinaryTxActive = false;
    });
}

QString UI_Constructor::createMessageTransmitQueue(QString const &text,
                                                   bool reset, bool isData,
                                                   bool *pDisableTypeahead) {
    if (reset) {
        resetMessageTransmitQueue();
    }

    auto frames = buildMessageFrames(text, isData, pDisableTypeahead);

    // [attemptviz] Frames are known now, so refresh the attempt
    // with the real transmit time -- same parser as the enqueue
    // call, one authority for both. Auto-replies stay silent here
    // for the same reason they do at enqueue (see enqueueMessage);
    // the flag rides the queue-injection snapshot because only the
    // text survives to this point.
    if (!m_lastQueueInjectedAutoReply)
        noteAttemptFromText(text, frames.length());
    // [#178] Keep the composed text for the query capture at TX end.
    m_lastComposedMessage = text;

    QStringList lines;
    foreach (auto frame, frames) {
#ifdef JS8_ENABLE_JTTY
        // [JTTY] an entry is the message text itself, not a JS8 frame
        if (m_nSubMode == Varicode::JS8CallJTTY) {
            // [audit L13] every piece but the last already carries its
            // separator (buildJttyFrames): add one only where missing
            lines.append(frame.first.endsWith(QLatin1Char(' '))
                             ? frame.first
                             : frame.first + QLatin1Char(' '));
            continue;
        }
#endif
        auto dt = DecodedText(frame.first, frame.second, m_nSubMode);
        lines.append(dt.message());
    }

    m_txFrameQueue.append(frames);
    m_txFrameCount += frames.length();

    // TODO: jsherer - move this outside of create message transmit queue
    // if we're transmitting a message to be displayed, we should bump the
    // repeat buttons... "Bump the repeat buttons" from 2018 probably translates
    // to "stop automatic transmission loops" in 2025: qCDebug(mainwindow_js8)
    // << "Cancel HB and CQ transmit loops in createMessageTransmitQueue";
    // m_cq_loop->onLoopCancel();
    // m_hb_loop->onLoopCancel();
    // But the loops cause this code to be executed as part of their
    // normal operation, when the first transmission is sent.
    // So the cancelation makes it impossible to iterate through the loop a
    // second time.

    // return the text
    return lines.join("");
}

void UI_Constructor::restoreMessage() {
    if (m_lastTxMessage.isEmpty()) {
        return;
    }
    // Normalize non-breaking spaces to regular spaces to prevent
    // accumulating extra spaces on each restore cycle
    auto text = Varicode::rstrip(m_lastTxMessage);
    text.replace(QChar(0xA0), QChar(' '));
    // [#270 2026-09-21, operator: "is there any case where the js8call
    // checksum should be included in Restore previous message?"] No.
    // m_lastTxMessage is the WIRE text, checksum and all. Re-sending
    // unedited is unaffected either way -- buildMessageFrames strips a
    // valid checksum on recall and appends an identical fresh one --
    // so keeping it buys nothing, while EDITING the restored text
    // turns it into junk: the checksum covers the body after the
    // directed command, so changing the target (not the relay head,
    // which is outside the hash) leaves a suffix that no longer
    // validates, is therefore NOT stripped, and goes on the air as a
    // word inside the new body with a second checksum behind it --
    // "K7RIE E? F!701C 1JB XYZ". The receiver's check passes because
    // it hashes the junk too. Same family as #243's trailing space.
    // Latent, not observed in the field logs as of today.
    //
    // VALIDATE before removing, the same test buildMessageFrames uses
    // on recall and the monitor backfill uses on our own lines, so a
    // body that genuinely ends in three checksum-shaped characters
    // cannot be truncated. 6 before 3: a 32-bit tail is longer.
    for (int const tail : {6, 3}) {
        if (text.length() < tail + 2 ||
            text.at(text.length() - tail - 1) != QLatin1Char(' '))
            continue;
        QString const suffix = text.right(tail);
        QString const body = text.left(text.length() - tail - 1);
        // WHAT WAS HASHED is the body after the addressing and the
        // directed command, and how many leading tokens that is
        // depends on the form: "CALL> rest", "CALL CMD rest",
        // "CALL MSG TO:X rest". Try the whole body, then with one,
        // two and three leading tokens dropped. A 16-bit false hit
        // is 1 in 65536 per try, against a certain defect if we
        // guess the form wrong and leave the suffix in place.
        bool hit = false;
        QString cand = body;
        for (int drop = 0; drop <= 3 && !hit; ++drop) {
            hit = tail == 6 ? Varicode::checksum32Valid(suffix, cand)
                            : Varicode::checksum16Valid(suffix, cand);
            int const sp = cand.indexOf(QLatin1Char(' '));
            if (sp < 0)
                break;
            cand = cand.mid(sp + 1);
        }
        if (hit) {
            text = body;
            break;
        }
    }
    addMessageText(text, true);
}

/**
 * @brief Resets the frame-level transmission state after a message completes.
 *
 * This function clears the frame queue and resets frame counters, preparing
 * the system for the next message transmission. Importantly, it does NOT
 * clear m_txMessageQueue, which holds pending high-level messages (e.g.,
 * queued APRS relay messages) that should be transmitted after the current
 * transmission completes.
 *
 * @note Called via resetMessage() -> on_stopTxButton_clicked() when
 *       transmission ends.
 */
void UI_Constructor::resetMessageTransmitQueue() {
    m_txFrameCount = 0;
    m_txFrameCountSent = 0;
    m_txFrameQueue.clear();
    m_txQueueStartTime = QDateTime();  // invalidate countdown start
    // Note: m_txMessageQueue is intentionally NOT cleared here.
    // It holds pending messages (e.g., APRS relay messages) that should
    // be transmitted after the current transmission completes.

    // reset the total message sent
    m_totalTxMessage.clear();
}

QPair<QString, int> UI_Constructor::popMessageFrame() {
    if (m_txFrameQueue.isEmpty()) {
        return QPair<QString, int>{};
    }
    return m_txFrameQueue.dequeue();
}

void UI_Constructor::currentTextChanged() {
    // [operator 2026-10-13/14] The 80-character box limit at JTTY speed
    // (dev 499.55/56) is DROPPED, in JTTY and JS8 modes: long text is
    // cut into successive JTTY messages in buildJttyFrames.
    auto const text = ui->extFreeTextMsgEdit->toPlainText();

    // keep track of dirty flags
    m_txTextDirty = text != m_txTextDirtyLastText;
    m_txTextDirtyLastText = text;

    // immediately update the display
    updateButtonDisplay();
    updateTextDisplay();
}

void UI_Constructor::tableSelectionChanged(QItemSelection const &,
                                           QItemSelection const &) {
    // Selection logic is handled by explicit click handlers.
    // This signal handler only updates text display state.
    // Don't steal focus here — this fires on periodic table rebuilds.
    currentTextChanged();
}

QList<QPair<QString, int>>
UI_Constructor::buildMessageFrames(const QString &text, bool isData,
                                   bool *pDisableTypeahead) {
#ifdef JS8_ENABLE_JTTY
    if (m_nSubMode == Varicode::JS8CallJTTY) {
        // isData is the typeahead's "force data frames" flag (set on
        // every continuation send), not native binary -- binary frames
        // are injected by injectNativeMarkerFrame and never come here.
        // [audit L14 2026-10-14] JTTY has no frame-type header, but the
        // flag also stops the JS8 builder from re-addressing a typeahead
        // continuation, so it is passed through with the JS8 rule.
        if (pDisableTypeahead) *pDisableTypeahead = false;
        m_txChecksumTail = 0;
        return buildJttyFrames(text, m_txFrameCountSent > 0 && isData,
                               pDisableTypeahead);
    }
#endif
    // prepare selected callsign for directed message
    QString selectedCall = callsignSelected();

    // prepare compound
    QString mycall = m_config.my_callsign();
    QString mygrid = m_config.my_grid().left(4);

    bool forceIdentify = !m_config.avoid_forced_identify();

    // TODO: might want to be more explicit?
    bool forceData = m_txFrameCountSent > 0 && isData;

    Varicode::MessageInfo info;
    auto frames = Varicode::buildMessageFrames(mycall, mygrid, selectedCall,
                                               text, forceIdentify, forceData,
                                               m_nSubMode, &info);

    if (pDisableTypeahead) {
        // checksummed commands should not allow typeahead
        *pDisableTypeahead = (!info.dirCmd.isEmpty() &&
                              Varicode::isCommandChecksumed(info.dirCmd));
    }
    // [operator 2026-09-20] remember how much checksum the wire text
    // ends with, for the station-monitor feed of our own transmission
    m_txChecksumTail = info.checksumSize == 32 ? 6
                     : info.checksumSize == 16 ? 3 : 0;

#if 0
    qCDebug(mainwindow_js8) << "frames:";
    foreach(auto frame, frames){
        auto dt = DecodedText(frame.frame, frame.bits);
        qCDebug(mainwindow_js8) << "->" << frame << dt.message() << Varicode::frameTypeString(dt.frameType());
    }
#endif

    return frames;
}

bool UI_Constructor::prepareNextMessageFrame() {
    // check to see if the last i3bit was a last bit
    bool i3bitLast = (m_i3bit & Varicode::JS8CallLast) == Varicode::JS8CallLast;

    // TODO: should this be user configurable?
    bool shouldForceDataForTypeahead = !i3bitLast;

    // reset i3
    m_i3bit = Varicode::JS8Call;

    // typeahead
    // [TODO #107] Gated off during a native-binary send: this branch
    // CLEARS m_txFrameQueue and rebuilds it from the text box — which
    // would vaporize queued binary frames. The box is read-only under
    // the ARQ session lock anyway; this is defense in depth.
    bool shouldDisableTypeahead = false;
    if (!m_nativeBinaryTxActive && ui->extFreeTextMsgEdit->isDirty() &&
        !ui->extFreeTextMsgEdit->isEmpty()) {
        // block edit events while computing next frame
        QString newText;
        ui->extFreeTextMsgEdit->setReadOnly(true);
        {
            auto sent = ui->extFreeTextMsgEdit->sentText();
            auto unsent = ui->extFreeTextMsgEdit->unsentText();
            qCDebug(mainwindow_js8) << "text dirty for typeahead\n"
                                    << sent << "\n"
                                    << unsent;
            m_txFrameQueue.clear();
            m_txFrameCount = 0;

            newText = appendMessage(unsent, shouldForceDataForTypeahead,
                                    &shouldDisableTypeahead);

            // if this was the last frame, append a newline
            if (i3bitLast) {
                m_totalTxMessage.append("\n");
                newText.prepend("\n");
            }

            qCDebug(mainwindow_js8) << "unsent replaced to" << "\n" << newText;
        }
        // [#146 lockhold 2026-08-18] PRESERVE the ARQ-response lock:
        // the injected ACK/NACK text flows through this very path
        // (dirty box), and the unconditional restore here unlocked
        // the box for the whole response TX — the operator could
        // type into the displayed ACK and queue a new message over
        // the peer's next chunk (third report of this family).
        ui->extFreeTextMsgEdit->setReadOnly(shouldDisableTypeahead ||
                                            m_arqResponseRestorePending);
        ui->extFreeTextMsgEdit->replaceUnsentText(newText, true);
        ui->extFreeTextMsgEdit->setClean();
    }

    QPair<QString, int> f = popMessageFrame();
    auto frame = f.first;
    auto bits = f.second;

    // if not the first frame, ensure first bit is not set
    if (m_txFrameCountSent > 0) {
        bits &= ~Varicode::JS8CallFirst;
    }

    // if last frame, ensure the last bit is set
    if (m_txFrameQueue.isEmpty()) {
        bits |= Varicode::JS8CallLast;
    }

    if (frame.isEmpty()) {
        m_nextFreeTextMsg.clear();
        updateTxButtonDisplay();
        return false;
    }

    // [BUILD 342.17 selfDecode] Subspace TX keeps audio capture ON
    // (ring continuity — TODO #72), so wherever TX audio reaches the
    // RX input (bench loopback, radio monitor) the async decoder
    // decodes OUR OWN frames ~4 s after they air — bench 2026-07-20:
    // self-decoded retry markers painted a second interleaved lane in
    // the conversation window, and self-decoded binary frames
    // polluted our own orphan store. Seed the SAME dupe cache the RX
    // dedup checks (self-frames are bit-exact by definition); the
    // seed has no absPos so the FT2 time-window rule applies —
    // widened to 12 s in processDecodeEvent for exactly this case.
    // [FREQDEDUP 2026-09-30] The seed MUST carry our own transmit offset.
    // The dupe test now requires the frequencies to agree as well as the
    // time, and this seed used to store nothing -- leave it at nothing and
    // our self-decode arrives at our TX offset, fails to match, and our
    // own transmissions start appearing in the conversation window, which
    // is the exact regression this seed exists to prevent. Same value the
    // transmit path logs, so the seed and the self-decode agree.
    m_messageDupeCache[FrameCacheKey(0, frame)].add(
        {QDateTime::currentDateTimeUtc(), 0, freq() + m_XIT},
        JS8::Submode::rxThreshold(m_nSubMode));   // [PLACEKEY] its own place

    // [TODO #107] Native-binary frame: the 12-char container holds RAW
    // payload bits, not varicode — a DecodedText build here would
    // misparse them into garbage. Skip the text accounting entirely:
    // no m_totalTxMessage append, no charsSent/strike-through, no
    // conversation-panel display (the chunk's MARKER text, sent via
    // the normal path, is the operator-visible artifact). Keep the
    // frame-count bookkeeping so the First-clear rule above stays
    // consistent for anything queued behind us.
    if (bits & Varicode::JS8CallNativeBinary) {
        m_txFrameCountSent += 1;
        m_nextFreeTextMsg = frame;
        m_i3bit = bits;
        qWarning() << "[V3-TX] frame staged:"
                   << "queueRemaining=" << m_txFrameQueue.size()
                   << "frame=" << frame;
        updateTxButtonDisplay();
        return true;
    }

    // append this frame to the total message sent so far
    auto dt = DecodedText(frame, bits, m_nSubMode);
    // [audit M13, 2026-10-14] A JTTY piece is plain text: the JS8 unpack
    // turned a 12+ character word with no space ("CONGRATULATIONS", an
    // 80-character hard cut) into whatever the 72-bit decode yields.
    // The air was right; the window, the accumulator and the monitors
    // were not.
    QString const frameText =
#ifdef JS8_ENABLE_JTTY
        m_nSubMode == Varicode::JS8CallJTTY ? frame :
#endif
                                              dt.message();
    m_totalTxMessage.append(frameText);
    ui->extFreeTextMsgEdit->setCharsSent(m_totalTxMessage.length());
    m_txFrameCountSent += 1;
    if (m_txFrameCountSent == 1)
        m_txFirstFrameUtc = DriftingDateTime::currentDateTimeUtc(); // [#259]
    // [TODO #143 fullrestore] During a chunked-ARQ send each sub-msg
    // is its own TX cycle, so this per-frame assignment would leave
    // the restore buffer holding the last sub-msg's WIRE text
    // (addressing + marker) instead of the operator's message. The
    // pristine full body is stored once at dispatch (startTx ARQ
    // path); keep it. Non-ARQ sends behave exactly as before.
    if (!(m_chunkedArq && m_chunkedArq->hasActiveTxSession()))
        m_lastTxMessage = m_totalTxMessage;
    qCDebug(mainwindow_js8) << "total sent:" << m_txFrameCountSent << "\n"
                            << m_totalTxMessage;

    // display the frame...
    if (m_txFrameQueue.isEmpty()) {
        displayTextForFreq(
            QString("%1 %2 ").arg(frameText).arg(m_config.eot()), freq(),
            DriftingDateTime::currentDateTimeUtc(), true, false, true, m_nSubMode);
        // [stamon] Our own side of the conversation: the message is
        // fully on the air at its last frame; the wire text carries
        // our "CALL: " prefix, so membership sees every party.
        if (!m_stationMonitors.isEmpty()) {
            // [operator 2026-09-20 "take out the checksum in my msgs"]
            // Received messages reach the monitors after the checksum
            // check strips the checksum; our own wire text still carried
            // it ("... E? F!701C -5I"). Strip the same tail so both
            // sides of a monitor read alike.
            QString monText = Varicode::rstrip(m_totalTxMessage);
            int const tail = m_txChecksumTail;
            if (tail > 0 && monText.length() > tail + 1 &&
                monText.at(monText.length() - tail - 1) == QLatin1Char(' '))
                monText = monText.left(monText.length() - tail - 1);
            // [#259 2026-09-20] stamped with the FIRST frame's time: the
            // pane and every received monitor line use the first frame,
            // so a 4-frame message read 56 s later here than there.
            // [operator 2026-10-13] A JTTY transmission addresses by
            // the JTTY forms ("K9AVT DE WM8Q ..."), never "FROM: TO":
            // the addressee rule names the party the monitor admits by.
            QString txTo;
#ifdef JS8_ENABLE_JTTY
            if (m_nSubMode == Varicode::JS8CallJTTY)
                txTo = jttyLineAddressee(monText);
#endif
            feedStationMonitors(
                m_config.my_callsign(), txTo, QString(), monText,
                freq(),
                m_txFirstFrameUtc.isValid()
                    ? m_txFirstFrameUtc
                    : DriftingDateTime::currentDateTimeUtc(),
                m_nSubMode);
        }
    } else {
        displayTextForFreq(frameText, freq(),
                           DriftingDateTime::currentDateTimeUtc(), true,
                           m_txFrameCountSent == 1, false, m_nSubMode);
    }

    m_nextFreeTextMsg = frame;
    m_i3bit = bits;

    // [TX-CADENCE 2026-06-09] log when m_nextFreeTextMsg becomes
    // non-empty — this is the moment the PTT gate's
    // "msgLength > 0" condition flips true. Paired with the stopTx
    // entry log and the next [FT2-TX] PTT-up log, we get the full
    // timing chain: stopTx → prepareNextMessageFrame → next PTT.
    qWarning() << "[TX-CADENCE] prepareNextMessageFrame set"
               << "msgLength=" << QStringView(frame).trimmed().length()
               << "nowMs=" << QDateTime::currentMSecsSinceEpoch();

    updateTxButtonDisplay();

    return true;
}

bool UI_Constructor::isFreqOffsetFree(int const f, int const bw) {
    // if this frequency is our current frequency, it's free.
    // [#258 2026-09-20] The stock clause "or it's in our directed
    // cache" is gone. It dated from a design where this picker placed
    // REPLIES, and meant "the traffic on the caller's offset is the
    // caller, answer there". Replies now go straight to the caller's
    // offset; the picker's only remaining user is heartbeat/CQ
    // placement, where a station that called us two minutes ago is
    // exactly who not to transmit over. The clause was dead anyway
    // (the cache was never fed) until #258 started feeding it for the
    // band-activity color.

    if (freq() == f)
        return true;

    // Run through the band activity; if there's no activity for a given
    // offset, or we last received on it more than 30 seconds ago, then
    // it's free. If it's an occupied slot within the bandwidth of where
    // we'd like to transmit, then it's not free.

    auto const now = DriftingDateTime::currentDateTimeUtc();

    for (auto [offset, activity] : m_bandActivity.asKeyValueRange()) {
        if (activity.isEmpty() ||
            activity.last().utcTimestamp.secsTo(now) >= 30)
            continue;

        if (qAbs(offset - f) < bw)
            return false;
    }

    return true;
}

int UI_Constructor::findFreeFreqOffset(int fmin, int fmax, int bw) {
    int nslots = (fmax - fmin) / bw;

    int f = fmin;
    for (int i = 0; i < nslots; i++) {
        f = fmin + bw * (QRandomGenerator::global()->generate() % nslots);
        if (isFreqOffsetFree(f, bw)) {
            return f;
        }
    }

    for (int i = 0; i < nslots; i++) {
        f = fmin + (QRandomGenerator::global()->generate() % (fmax - fmin));
        if (isFreqOffsetFree(f, bw)) {
            return f;
        }
    }

    // return fmin if there's no free offset
    return fmin;
}

#if 0
// schedulePing
void UI_Constructor::scheduleHeartbeat(bool first){
    auto timestamp = DriftingDateTime::currentDateTimeUtc();

    // if we have the heartbeat interval disabled, return early, unless this is a "heartbeat now"
    if(!m_config.heartbeat() && !first){
        heartbeatTimer.stop();
        return;
    }

    // remove milliseconds
    auto t = timestamp.time();
    t.setHMS(t.hour(), t.minute(), t.second());
    timestamp.setTime(t);

    // round to 15 second increment
    int secondsSinceEpoch = (timestamp.toMSecsSinceEpoch()/1000);
    int delta = roundUp(secondsSinceEpoch, 15) + 1 + (first ? 0 : qMax(1, m_config.heartbeat()) * 60) - secondsSinceEpoch;
    timestamp = timestamp.addSecs(delta);

    // 25% of the time, switch intervals
    float prob = (float) QRandomGenerator::global()->generate() / (RAND_MAX);
    if(prob < 0.25){
        timestamp = timestamp.addSecs(15);
    }

    m_nextHeartbeat = timestamp;
    m_nextHeartbeatQueued = false;
    m_nextHeartPaused = false;

    if(!heartbeatTimer.isActive()){
        heartbeatTimer.setInterval(1000);
        heartbeatTimer.start();
    }
}

// pausePing
void UI_Constructor::pauseHeartbeat(){
    m_nextHeartPaused = true;

    if(heartbeatTimer.isActive()){
        heartbeatTimer.stop();
    }
}

// unpausePing
void UI_Constructor::unpauseHeartbeat(){
    scheduleHeartbeat(false);
}

// checkPing
void UI_Constructor::checkHeartbeat(){
    if(m_config.heartbeat() <= 0){
        return;
    }
    auto secondsUntilHeartbeat = DriftingDateTime::currentDateTimeUtc().secsTo(m_nextHeartbeat);
    if(secondsUntilHeartbeat > 5 && m_txHeartbeatQueue.isEmpty()){
        return;
    }
    if(m_nextHeartbeatQueued){
        return;
    }
    if(m_tx_watchdog){
        return;
    }
    // [hbgate 2026-09-04] The mode owns the radio: no scheduled HB
    // beacon during auto-route or an ARQ session (same discipline
    // as HB acks). Plain return -- the loop re-fires after the mode
    // ends, nothing queued into a listening window.
    if (m_autoRouteActive ||
        (m_chunkedArq && (m_chunkedArq->hasActiveRxTransfer() ||
                          m_chunkedArq->hasActiveTxSession()))) {
        return;
    }

    // idle heartbeat watchdog!
    if (m_config.watchdog() && m_idleMinutes >= m_config.watchdog ()){
      tx_watchdog (true);       // disable transmit
      return;
    }

    prepareHeartbeat();
}

// preparePing
void UI_Constructor::prepareHeartbeat(){
    QStringList lines;

    QString mycall = m_config.my_callsign();
    QString mygrid = m_config.my_grid().left(4);

    // JS8Call Style
    if(m_txHeartbeatQueue.isEmpty()){
        lines.append(QString("%1: HEARTBEAT %2").arg(mycall).arg(mygrid));
    } else {
        while(!m_txHeartbeatQueue.isEmpty() && lines.length() < 1){
            lines.append(m_txHeartbeatQueue.dequeue());
        }
    }

    // Choose a ping frequency
    auto f = m_config.heartbeat_anywhere() ? -1 : findFreeFreqOffset(500, 1000, 50);

    auto text = lines.join(QChar('\n'));
    if(text.isEmpty()){
        return;
    }

    // Queue the ping
    enqueueMessage(PriorityLow, text, f, [this](){
        m_nextHeartbeatQueued = false;
    });

    m_nextHeartbeatQueued = true;
}
#endif

// [#148 split Send] See header. Widget enabled full-time (arrow
// half must stay reachable); Send side grayed via [sendOff] and
// click-guarded below.
void UI_Constructor::setSendSideEnabled(bool const on) {
    if (m_sendSideOn == on)
        return;
    m_sendSideOn = on;
    ui->startTxButton->setEnabled(true); // whole widget stays live
    ui->startTxButton->setProperty("sendOff", !on);
    ui->startTxButton->style()->unpolish(ui->startTxButton);
    ui->startTxButton->style()->polish(ui->startTxButton);
}

void UI_Constructor::on_startTxButton_toggled(bool checked) {
    // [#148 split Send] Send-side disabled: swallow the click (the
    // arrow half remains live — its menu actions carry their own
    // enable states, build-367 chevron convention).
    if (checked && !m_sendSideOn) {
        QSignalBlocker const block(ui->startTxButton);
        ui->startTxButton->setChecked(false);
        // [#327 item 5, operator 2026-10-29] A click on the greyed Send
        // while a remote hold has TX off was swallowed with no feedback
        // (live test: the status bar line alone was missed). Say why in
        // a box that closes itself; kSendRefusedBoxS = 5 s, chosen.
        // Non-modal and never activating (#212: a box that grabs focus
        // during a receive puts the operator's keystrokes on the air).
        if (m_txDisabledRemote) {
            QString const why = txOffReason();
            qWarning() << "[TX-CAUSE] send refused (button):" << why;
            showTxRefused(tr("Send refused"), why);
        }
        return;
    }
    if (checked) {
        startTx();
    } else {
        // [BUILD 353 haltwrap2 2026-08-02] MECHANICAL, not the
        // operator slot. This toggled(false) fires both from the
        // operator un-clicking Send AND programmatically — notably
        // resetMessage()'s uncheck at the end of every completed
        // burst. Under the old longterm-flag ritual the nested signal
        // chain was accidentally protected (flag still false inside
        // the toggle window); deleting the flag exposed it, and the
        // first rxguard build halted every V3 transfer 3 ms after
        // chunk 1 finished airing (field log 2026-08-02 03:25:29:
        // stopTx → resetMessage → uncheck → toggled(false) → operator
        // slot → haltAll → sendFailed "halted", totalRetries=0).
        // Un-clicking Send means "stop sending" — session-kill is the
        // Halt button's job alone.
        qWarning() << "[TX-CAUSE] stopTx: startTxButton unchecked"
                   << "(mechanical) — box cleared by resetMessage";
        resetMessage();
        stopTxMechanical();
        stopTx();
    }
}

void UI_Constructor::toggleTx(bool start) {
    if (start && ui->startTxButton->isChecked()) {
        return;
    }
    if (!start && !ui->startTxButton->isChecked()) {
        return;
    }
    qCDebug(mainwindow_js8)
        << "toggleTx(" << start << ") setting the TX button.";
    ui->startTxButton->setChecked(start);
    ui->extFreeTextMsgEdit->setFocus();
}

void UI_Constructor::on_logQSOButton_clicked() // Log QSO button
{
    QString call = callsignSelected();
    if (m_callSelectedTime.contains(call)) {
        m_dateTimeQSOOn = m_callSelectedTime[call];
    }
    if (!m_dateTimeQSOOn.isValid()) {
        m_dateTimeQSOOn = DriftingDateTime::currentDateTimeUtc();
    }
    auto dateTimeQSOOff = DriftingDateTime::currentDateTimeUtc();
    if (dateTimeQSOOff < m_dateTimeQSOOn)
        dateTimeQSOOff = m_dateTimeQSOOn;

    if (call.startsWith("@")) {
        call = "";
    }
    // [operator 2026-10-16] the list SHOWN (in JTTY mode the JTTY
    // stations' own list), as every other call-list consumer reads
    auto const &shown = shownCallActivity();
    QString grid = "";
    if (shown.contains(call)) {
        grid = shown[call].grid;
    }
    QString opCall = m_opCall;
    if (opCall.isEmpty()) {
        opCall = m_config.my_callsign();
    }

    QString comments = ui->textEditRX->textCursor().selectedText();

    // [operator 2026-10-19] the log dialog opens on the main window's
    // monitor (it has no parent window to follow). This covers the
    // re-show below; a new QSO places it after its saved position loads
    // (LogQSO::loadSettings, anchor set at construction).
    JS8::keepOnScreenOf(m_logDlg.data(), this);

    // don't reset the log window if the call hasn't changed.
    if (!m_logDlg->currentCall().isEmpty() &&
        call.trimmed() == m_logDlg->currentCall()) {
        m_logDlg->show();
        return;
    }

    // kj4ctd - hackish but I don't see anywhere else that we set rptSent
    if (shown.contains(call)) {
        auto cd = shown[call];
        if (cd.snr > -50) {
            m_rptSent = Varicode::formatSNR(cd.snr);
        }
    }

    // [operator 2026-10-16] A QSO in JTTY MODE is logged as mode JTTY --
    // what WSJT-X 3.3 writes (ADIF MODE=JTTY, no SUBMODE). JS8 mode at
    // JTTY speed stays JS8 (MFSK/JS8 in ADIF), as every JS8 speed.
    QString const logMode =
#ifdef JS8_ENABLE_JTTY
        jttyMode() ? QStringLiteral("JTTY") :
#endif
        QStringLiteral("JS8");
    m_logDlg->initLogQSO(call.trimmed(), grid.trimmed(), logMode, m_rptSent,
                         m_rptRcvd, m_dateTimeQSOOn, dateTimeQSOOff,
                         m_freqNominal + freq(), m_config.my_callsign(),
                         m_config.my_grid(), opCall, comments);
}

void UI_Constructor::acceptQSO(
    QDateTime const &QSO_date_off, QString const &call, QString const &grid,
    Frequency dial_freq, QString const &mode, QString const &submode,
    QString const &rpt_sent, QString const &rpt_received,
    QString const &comments, QString const &name, QDateTime const &QSO_date_on,
    QString const &operator_call, QString const &my_call,
    QString const &my_grid, QByteArray const &ADIF,
    QVariantMap const &additionalFields) {
    QString date = QSO_date_on.toString("yyyyMMdd");
    m_logBook.addAsWorked(m_hisCall, m_config.bands()->find(m_freqNominal),
                          mode, submode, grid, date, name, comments);

    qCDebug(mainwindow_js8) << "acceptQSO rptSent (" << m_rptSent << ")";
    qCDebug(mainwindow_js8) << "acceptQSO rptRcvd (" << m_rptRcvd << ")";

    // Log to JS8Call API
    if (canSendNetworkMessage()) {
        sendNetworkMessage(
            "LOG.QSO", QString(ADIF),
            {{"_ID", QVariant(-1)},
             {"UTC.ON", QVariant(QSO_date_on.toMSecsSinceEpoch())},
             {"UTC.OFF", QVariant(QSO_date_off.toMSecsSinceEpoch())},
             {"CALL", QVariant(call)},
             {"GRID", QVariant(grid)},
             {"FREQ", QVariant(dial_freq)},
             {"MODE", QVariant(mode)},
             {"SUBMODE", QVariant(submode)},
             {"RPT.SENT", QVariant(rpt_sent)},
             {"RPT.RECV", QVariant(rpt_received)},
             {"NAME", QVariant(name)},
             {"COMMENTS", QVariant(comments)},
             {"STATION.OP", QVariant(operator_call)},
             {"STATION.CALL", QVariant(my_call)},
             {"STATION.GRID", QVariant(my_grid)},
             {"EXTRA", additionalFields}});
    }

    // Log to N1MM Logger
    if (m_config.broadcast_to_n1mm() && m_config.valid_n1mm_info()) {
        const QHostAddress n1mmhost = QHostAddress(m_config.n1mm_server_name());
        QUdpSocket _sock;
        auto rzult = _sock.writeDatagram(ADIF + " <eor>", n1mmhost,
                                         quint16(m_config.n1mm_server_port()));
        if (rzult == -1) {
            bool hidden = m_logDlg->isHidden();
            m_logDlg->setHidden(true);
            JS8MessageBox::warning_message(
                this, tr("Error sending log to N1MM"),
                tr("Write returned \"%1\"").arg(rzult));
            m_logDlg->setHidden(hidden);
        }
    }

    // Log to N3FJP Logger
    if (m_config.broadcast_to_n3fjp() && m_config.valid_n3fjp_info()) {
        QString data = QString("<CMD>"
                               "<ADDDIRECT>"
                               "<EXCLUDEDUPES>TRUE</EXCLUDEDUPES>"
                               "<STAYOPEN>FALSE</STAYOPEN>"
                               "<fldDateStr>%1</fldDateStr>"
                               "<fldTimeOnStr>%2</fldTimeOnStr>"
                               "<fldCall>%3</fldCall>"
                               "<fldGridR>%4</fldGridR>"
                               "<fldBand>%5</fldBand>"
                               "<fldFrequency>%6</fldFrequency>"
                               "<fldMode>%13</fldMode>"
                               "<fldOperator>%7</fldOperator>"
                               "<fldNameR>%8</fldNameR>"
                               "<fldComments>%9</fldComments>"
                               "<fldRstS>%10</fldRstS>"
                               "<fldRstR>%11</fldRstR>"
                               "%12"
                               "</CMD>");

        data = data.arg(QSO_date_on.toString("yyyy/MM/dd"));
        data = data.arg(QSO_date_on.toString("H:mm"));
        data = data.arg(call);
        data = data.arg(grid);
        data = data.arg(m_config.bands()->find(dial_freq).replace("m", ""));
        data = data.arg(Radio::frequency_MHz_string(dial_freq));
        data = data.arg(operator_call);
        data = data.arg(name);
        data = data.arg(comments);
        data = data.arg(rpt_sent);
        data = data.arg(rpt_received);

        int other = 0;
        QStringList additional;
        if (!additionalFields.isEmpty()) {
            foreach (auto key, additionalFields.keys()) {
                QString n3key;
                if (N3FJP_ADIF_MAP.contains(key)) {
                    n3key = N3FJP_ADIF_MAP.value(key);
                } else {
                    other++;
                    n3key = N3FJP_ADIF_MAP.value(QString("*%1").arg(other));
                }

                if (n3key.isEmpty()) {
                    break;
                }
                auto value = additionalFields[key].toString();
                additional.append(QString("<%1>%2</%1>").arg(n3key).arg(value));
            }
        }
        data = data.arg(additional.join(""));
        // [operator 2026-10-16] the logged mode, never a fixed "JS8": the
        // ADIF pair MFSK/JS8 is "JS8" to N3FJP, JTTY is "JTTY"
        data = data.arg(submode.isEmpty() ? mode : submode);

        auto host = m_config.n3fjp_server_name();
        auto port = m_config.n3fjp_server_port();

        if (m_n3fjpClient->sendNetworkMessage(host, port, data.toLocal8Bit(),
                                              true, 500)) {
            QTimer::singleShot(300, this, [this, host, port]() {
                m_n3fjpClient->sendNetworkMessage(
                    host, port, "<CMD><CHECKLOG></CMD>", true, 100);
                m_n3fjpClient->sendNetworkMessage(host, port, "\r\n", true,
                                                  100);
            });
        } else {
            bool hidden = m_logDlg->isHidden();
            m_logDlg->setHidden(true);
            JS8MessageBox::warning_message(
                this, tr("Error sending log to N3FJP"),
                tr("Write failed for \"%1:%2\"").arg(host).arg(port));
            m_logDlg->setHidden(hidden);
        }
    }

    /**
     * @brief Log QSO to WSJT-X Protocol
     *
     * Sends QSO logged information to WSJT-X protocol clients. Sends both
     * the QSOLogged message and the LoggedADIF message (type 12) which
     * contains the ADIF formatted record. The ADIF message is what most
     * WSJT-X clients actually use for logging.
     */
    if (m_wsjtxMessageMapper && m_config.wsjtx_protocol_enabled()) {
        m_wsjtxMessageMapper->sendQSOLogged(QSO_date_off, call, grid, dial_freq,
                                            mode, rpt_sent, rpt_received,
                                            my_call, my_grid);
        // Also send ADIF formatted message (this is what clients actually use)
        if (m_wsjtxMessageClient) {
            m_wsjtxMessageClient->logged_ADIF(ADIF);
        }
    }

    // reload the logbook data
    m_logBook.init();

    clearCallsignSelected();

    displayCallActivity();

    m_dateTimeQSOOn = QDateTime{};
}

// [operator 2026-10-16] File > Import radio setup from WSJT-X (and the
// first-start offer). A new configuration is CLONED from the one in use
// with WSJT-X's radio, transmit, audio and calibration values copied in
// unchanged (same keys, same value format); call sign and grid only
// where ours are empty; for JTTY the new configuration starts on 14.090
// (a JTTY frequency, so JTTY mode). Then it is switched to.
bool UI_Constructor::importFromWsjtx() {
    auto const sources = WsjtxImport::findConfigurations();
    bool jttyAvailable = false;
#ifdef JS8_ENABLE_JTTY
    jttyAvailable = !m_superSpotterSeen; // a MAGNET station never uses JTTY
#endif
    WsjtxImport::Dialog dialog(sources, jttyAvailable, this);
    if (dialog.exec() != QDialog::Accepted) return false;
    auto const src = dialog.source();
    if (src.file.isEmpty()) return false;

    QVariantMap overrides;
    QStringList copied;
    for (auto it = src.values.constBegin(); it != src.values.constEnd(); ++it) {
        if (it.key() == QStringLiteral("MyCall") &&
            !m_config.my_callsign().trimmed().isEmpty())
            continue;
        if (it.key() == QStringLiteral("MyGrid") &&
            !m_config.my_grid().trimmed().isEmpty())
            continue;
        overrides.insert(QStringLiteral("Configuration/") + it.key(), it.value());
        copied << it.key();
    }
    QString use = QStringLiteral("JS8");
#ifdef JS8_ENABLE_JTTY
    if (dialog.forJtty()) {
        overrides.insert(QStringLiteral("Common/DialFreq"),
                         QVariant::fromValue(Radio::Frequency{14090000}));
        use = QStringLiteral("JTTY, 14.090");
    }
#endif
    // the clone is taken from the settings file: bring it up to date first
    writeSettings();
    QString const name =
        m_multi_settings->create_from_current(dialog.name(), overrides);
    qWarning() << "[WSJTX-IMPORT] new configuration" << name << "from"
               << src.file << "config" << src.config << "use" << use
               << "copied:" << copied.join(QLatin1Char(','));
    m_multi_settings->select_configuration(name);
    return true;
}

void UI_Constructor::on_actionModeJS8HB_toggled(bool) {
    // prep hb mode

    prepareHeartbeatMode(canCurrentModeSendHeartbeat() &&
                         ui->actionModeJS8HB->isChecked());
    displayActivity(true);

    setupJS8();
}

void UI_Constructor::on_actionHeartbeatAcknowledgements_toggled(bool) {
    // prep hb ack mode

    prepareHeartbeatMode(canCurrentModeSendHeartbeat() &&
                         ui->actionModeJS8HB->isChecked());
    displayActivity(true);

    setupJS8();
}

void UI_Constructor::on_actionModeMultiDecoder_toggled(bool checked) {
    Q_UNUSED(checked);

    displayActivity(true);

    setupJS8();
}

void UI_Constructor::on_actionModeReplicatorProtocol_toggled(bool checked) {
    // Single source of truth lives on ChunkedArq::Manager. Modulator
    // mirrors it via setArqRelax so the audio-thread side sees the
    // change atomically. prepareSending reads arqInProgress() directly
    // and combines with mode check.
    if (m_chunkedArq) {
        m_chunkedArq->setArqEnabled(checked);
    }
    // [TODO.md #58 build 268] First time the operator enables ARQ in
    // this program run, latch the multi-mode RX override true. Sticky
    // — never cleared. Unlocking Subspace decode for legacy-mode
    // operators is half the point of turning ARQ on: peers may send
    // chunked-DATA in FT2 / Subspace.
    if (checked && !m_arqMultiModeOverride) {
        m_arqMultiModeOverride = true;
        qWarning() << "[ARQ] multi-mode RX override latched ON via button";
    }
    if (m_modulator) {
        m_modulator->setArqRelax(checked);
    }
    // Refresh the comprehensive mode-flag summary on the top-right
    // modeButton so the "+ARQ" suffix appears / disappears immediately
    // without waiting for the next setSubmode / updateButtonDisplay
    // pass.
    updateModeButtonText();
    // Also refresh the status-bar mode_label so its " + ARQ" suffix
    // toggles in sync (setSubmode is the other write site and only
    // fires on actual submode change). [ssdetect] One authority for
    // the label now: updateModeStatusLabel (also carries the
    // Subspace-RX-off truth).
    updateModeStatusLabel();
    // Repaint the ARQ button so its background reflects the new
    // toggle state combined with the current callsign selection
    // (blue when both hold, gray otherwise). updateButtonDisplay is
    // the single source of truth for that two-input style decision.
    updateButtonDisplay();
    qWarning() << "[ARQ] Auto Repeat Request" << (checked ? "ENABLED" : "DISABLED");
}

void UI_Constructor::on_actionModeJS8Normal_triggered() { setupJS8(); }

void UI_Constructor::on_actionModeJS8Fast_triggered() { setupJS8(); }

void UI_Constructor::on_actionModeJS8Turbo_triggered() { setupJS8(); }

void UI_Constructor::on_actionModeJS8Slow_triggered() { setupJS8(); }

void UI_Constructor::on_actionModeJS8Ultra_triggered() { setupJS8(); }

void UI_Constructor::on_actionModeFT2_triggered() {
    setupJS8();
    speedChosenForTransmit(m_nSubMode); // the menu route (see the rule)
}

void UI_Constructor::on_actionModeJTTY_triggered() { setupJS8(); }
void UI_Constructor::on_actionModeJS8JTTY_triggered() {
    setupJS8();
    speedChosenForTransmit(m_nSubMode); // the menu route (see the rule)
}

// [ssdetect] Status-bar mode label: submode name, " + ARQ" when the
// reliability mode is active, and the Subspace-RX-off truth so a
// disabled decoder is never invisible (was inline in setSubmode).
void UI_Constructor::updateModeStatusLabel() {
    QString modeText = (m_nSubMode == Varicode::JS8CallFT2
        ? QString::fromUtf8("\xe2\x9a\xa1 Subspace")
        : JS8::Submode::name(m_nSubMode));
    if (ui->actionModeReplicatorProtocol &&
        ui->actionModeReplicatorProtocol->isChecked()) {
        modeText += QStringLiteral(" + ARQ");
    }
#ifdef JS8_ENABLE_FT2
    if (!m_l2Enabled) {
        modeText += QStringLiteral(" (Subspace RX OFF)");
    } else if (onJttyFrequency()) {
        modeText += QStringLiteral(" (Subspace RX off: JTTY frequency)"); // #311
    } else if (m_ssDecodeBorrowed) {
        modeText += QStringLiteral(" (Subspace RX on for ARQ)");
    }
#endif
    mode_label.setText(modeText);
}

// [ssdetect] The unlocked menu switch (visible only after the
// SuperSpotter signature has been seen; see noteSuperSpotterSeen).
void UI_Constructor::on_actionModeSubspaceDecode_toggled(bool checked) {
#ifdef JS8_ENABLE_FT2
    setSubspaceDecodeEnabled(checked, QStringLiteral("menu"));
    // [operator 2026-10-15] off while transmitting at Subspace speed: the
    // speed goes to Normal, never a speed we cannot hear (the mirror of
    // "Enable decoding of JTTY speed"). Only this OPERATOR switch does it;
    // the ARQ borrow and the API turn decoding off without moving speed.
    // A refused change (TX busy) leaves decoding on instead.
    if (!checked && m_nSubMode == Varicode::JS8CallFT2) {
        setSubmode(Varicode::JS8CallNormal);
        if (m_nSubMode == Varicode::JS8CallFT2)
            setSubspaceDecodeEnabled(true,
                                     QStringLiteral("speed change refused (TX busy)"));
    }
#else
    Q_UNUSED(checked);
#endif
}

void UI_Constructor::on_actionModeAutoreply_toggled(bool const on) {
    // [TODO #331, operator 2026-10-31] the clear-outgoing countdown runs
    // only while AUTO is on: AUTO on starts it for text already in the
    // box, AUTO off stops it (armClearOutgoing reads the toggle)
    armClearOutgoing();
    // [autoset, operator 2026-10-28] same bookkeeping as the TX enable
    // button: off by a remote command (TX.SET_AUTOREPLY sets
    // m_autoByRemote around its trigger) is remembered for the status
    // bar and the API, any other change clears it, and every change is
    // announced once as a TX.AUTOREPLY event (_ID -1). The idle watchdog
    // turns this off and restores it from its dialog: both announced,
    // "by operator", which is what an arbiter must treat them as.
    // [#327 item 4] operator wins, as for TX enable
    bool const overridden = on && m_autoDisabledRemote && !m_autoByRemote && !m_autoHoldExpired;
    m_autoDisabledRemote = !on && m_autoByRemote;
    if (m_autoHoldTimer) m_autoHoldTimer->stop(); // [holdtimeout] any change disarms
    if (m_autoAnnounced != int(on)) {
        m_autoAnnounced = int(on);
        qWarning() << "[AUTOREPLY]" << (on ? "on" : "off")
                   << (m_autoByRemote ? "by remote command"
                       : m_autoHoldExpired ? "by hold timeout"
                                           : "by operator")
                   << (overridden ? QStringLiteral("overriding remote hold (%1)").arg(m_autoHoldReason)
                                  : QString());
        if (overridden)
            showStatusMessage(tr("Remote Autoreply hold (%1) overridden by operator").arg(m_autoHoldReason));
        sendNetworkMessage("TX.AUTOREPLY", "",
                           {{"_ID", QVariant(-1)},
                            {"ENABLED", on},
                            {"REMOTE", m_autoDisabledRemote},
                            {"REASON", m_autoDisabledRemote ? m_autoHoldReason : QString()},
                            {"OVERRIDE", overridden},
                            {"EXPIRED", m_autoHoldExpired}});
        remotePushChanged();
    }
    // [acceptonce 2026-09-29, operator ruling] Turning auto-reply back
    // OFF re-arms the offer to turn it on. The once-per-session flag was
    // set when the prompt appeared and nothing ever cleared it, so after
    // enable-then-disable the next transfer failed in silence -- the one
    // outcome this prompt exists to prevent. This is the missing
    // symmetric half of setting the flag, not a new rule.
    // "Don't ask again" is checked separately and still wins, so the
    // operator keeps the permanent off switch.
    // The idle watchdog also turns auto-reply off (and restores it when
    // its dialog is dismissed), so it re-arms too. That is right: while
    // the watchdog has it off, a transfer really does fail, and the
    // operator is the one person who does not yet know it.
    if (!on) {
        m_autoreplyNudgeShown = false;
        qCWarning(mainwindow_js8)
            << "[CONFIRM] autoreply turned off; enable prompt re-armed";
    }
    // update the HB ack option (needs autoreply on)
    prepareHeartbeatMode(canCurrentModeSendHeartbeat() &&
                         ui->actionModeJS8HB->isChecked());

    // then update the js8 mode
    setupJS8();
}

bool UI_Constructor::canCurrentModeSendHeartbeat() const {
    // [JTTY, operator 2026-10-12] no heartbeat networking on a JTTY
    // frequency (noise to its users); CQ stays available.
    // [audit M5, 2026-10-14] ...nor in JTTY MODE chosen from the menu on
    // a JS8+JTTY frequency: the rule is the mode, not the frequency.
    if (jttyMode()) return false;
    return (m_nSubMode == Varicode::JS8CallFast ||
            m_nSubMode == Varicode::JS8CallNormal ||
            m_nSubMode == Varicode::JS8CallSlow ||
#ifdef JS8_ENABLE_JTTY
            m_nSubMode == Varicode::JS8CallJTTY || // [JTTY] legible HB text
#endif
            m_nSubMode == Varicode::JS8CallFT2);
}

// HB-ACK is the auto-reply that fires when we *hear* someone else's HB.
// It is intentionally narrower than canCurrentModeSendHeartbeat:
//   - Turbo: doesn't send HB at all, so it never has anything to ack.
//   - FT2/Subspace: HBs are HAILs — presence beacons that don't want
//     a swarm of SNR-report chatter; the user's HB-ACK preference is
//     preserved for when they switch back to Slow/Normal/Fast.
bool UI_Constructor::canCurrentModeAckHeartbeat() const {
    return (m_nSubMode == Varicode::JS8CallFast ||
            m_nSubMode == Varicode::JS8CallNormal ||
            m_nSubMode == Varicode::JS8CallSlow);
}

void UI_Constructor::prepareMonitorControls() {
    // on_monitorButton_toggled(!m_config.monitor_off_at_startup());
    ui->monitorTxButton->setChecked(!m_config.transmit_off_at_startup());
}

void UI_Constructor::prepareHeartbeatMode(bool enabled) {
    // Not all submodes supports HBs.
    m_hbModeAvailable = enabled;
    ui->hbMacroButton->setEnabled(enabled);
    if (!enabled) {
        if (m_hb_loop->isActive())
            qWarning() << "[HAIL-DIAG] loop cancelled: mode not available";
        m_hb_loop->onLoopCancel();
        ui->hbMacroButton->setChecked(false);
    }
    ui->actionHeartbeat->setEnabled(enabled);
    ui->actionModeJS8HB->setEnabled(canCurrentModeSendHeartbeat());
    ui->actionHeartbeatAcknowledgements->setEnabled(
        enabled && ui->actionModeAutoreply->isChecked());

#if 0
    if(enabled){
        m_config.addGroup("@HB");
    } else {
        m_config.removeGroup("@HB");
    }
#endif

#if 0
    //ui->actionCQ->setEnabled(!enabled);
    //ui->actionFocus_Message_Reply_Area->setEnabled(!enabled);

    // default to not displaying the other buttons
    // ui->cqMacroButton->setVisible(!enabled);
    // ui->replyMacroButton->setVisible(!enabled);
    // ui->snrMacroButton->setVisible(!enabled);
    // ui->infoMacroButton->setVisible(!enabled);
    // ui->macrosMacroButton->setVisible(!enabled);
    // ui->queryButton->setVisible(!enabled);
    // ui->extFreeTextMsgEdit->setVisible(!enabled);
    // if(enabled){
    //     ui->extFreeTextMsgEdit->clear();
    // }

    // show heartbeat and acks in hb mode only
    // ui->actionShow_Band_Heartbeats_and_ACKs->setChecked(enabled);
    // ui->actionShow_Band_Heartbeats_and_ACKs->setVisible(true);
    // ui->actionShow_Band_Heartbeats_and_ACKs->setEnabled(false);
#endif

    updateHBButtonDisplay();
    updateButtonDisplay();
}

void UI_Constructor::setupJS8() {
    m_nSubMode = Varicode::JS8CallNormal;

    if (ui->actionModeJS8Normal->isChecked())
        m_nSubMode = Varicode::JS8CallNormal;
    else if (ui->actionModeJS8Fast->isChecked())
        m_nSubMode = Varicode::JS8CallFast;
    else if (ui->actionModeJS8Turbo->isChecked())
        m_nSubMode = Varicode::JS8CallTurbo;
    else if (ui->actionModeJS8Slow->isChecked())
        m_nSubMode = Varicode::JS8CallSlow;
    else if (ui->actionModeJS8Ultra->isChecked())
        m_nSubMode = Varicode::JS8CallUltra;
#ifdef JS8_ENABLE_FT2
    else if (ui->actionModeFT2->isChecked())
        m_nSubMode = Varicode::JS8CallFT2;
#endif
#ifdef JS8_ENABLE_JTTY
    else if (ui->actionModeJTTY->isChecked() ||
             ui->actionModeJS8JTTY->isChecked())
        m_nSubMode = Varicode::JS8CallJTTY;
    // [JTTY] the menu and API routes derive the mode from the checked
    // action; on a JTTY frequency the frequency wins (see setSubmode):
    // JTTY speed AND JTTY mode.
    if (onJttyFrequency() && !ui->actionModeJTTY->isChecked()) {
        qWarning() << "[JTTY] setupJS8: JTTY frequency forces JTTY mode over"
                   << m_nSubMode;
        m_nSubMode = Varicode::JS8CallJTTY;
        // Explicit pair: the settings load runs before the exclusive
        // action group exists (startup 2026-10-12: both JTTY items
        // checked), so the group cannot be relied on here.
        ui->actionModeJS8JTTY->setChecked(false);
        ui->actionModeJTTY->setChecked(true);
    }
    // A JS8 frequency forcing JS8 mode lives in the entry transition
    // ONLY: here the dial can be unknown (settings load at startup),
    // and forcing then discarded the saved JTTY-mode choice before the
    // first transition could judge it.
    refreshJttyModeIndicators(); // the menu is the other way the mode changes
#endif

    // Only enable heartbeat/HAIL for modes that support it
    prepareHeartbeatMode(canCurrentModeSendHeartbeat() &&
                         ui->actionModeJS8HB->isChecked());

    // Update menu label: HAIL in Subspace, HB in other modes
    ui->actionModeJS8HB->setText(
        m_nSubMode == Varicode::JS8CallFT2
        ? "Enable HAIL Presence Beacon"
        : "Enable Heartbeat Networking (HB)");
    ui->actionHeartbeatAcknowledgements->setVisible(
        m_nSubMode != Varicode::JS8CallFT2);
    ui->actionHeartbeat->setText(
        m_nSubMode == Varicode::JS8CallFT2
        ? "Send Hailing Message..."
        : "Send &Heartbeat...");

    updateModeButtonText();

    m_wideGraph->setSubMode(m_nSubMode);
    m_wideGraph->setFilterMinimumBandwidth(
        JS8::Submode::bandwidth(m_nSubMode) +
        JS8::Submode::rxThreshold(m_nSubMode) * 2);

    enable_DXCC_entity(m_config.DXCC());
    m_config.frequencies()->filter(m_config.region(), Mode::JS8);
    m_FFTSize = JS8_NSPS / 2;
    Q_EMIT FFTSize(m_FFTSize);
    setup_status_bar();
    m_TRperiod = JS8::Submode::period(m_nSubMode);
    m_wideGraph->show();

    Q_ASSERT(JS8_NTMAX == 60);
    m_wideGraph->setPeriod(JS8::Submode::periodMS(m_nSubMode));
    m_detector->setTRPeriod(JS8_NTMAX); // safe: m_period is atomic

    // Update mode switch buttons and status bar label
    // Block signals to prevent setChecked() from re-triggering setSubmode()
    // 2026-06-07 (arq-statusfix): this setupJS8 path was the third
    // mode_label write site and was missing the " + ARQ" suffix.
    // [ssdetect labelall 2026-09-08] SAME family struck again: it
    // then predated the Subspace-RX-off suffix and overwrote it on
    // every mode change (field: "Normal" shown with decode off).
    // Now ALL label writes go through the ONE authority.
    updateModeStatusLabel();
    // Speed-mode buttons use canChangeSpeed (NO arqBusy gate) so the
    // operator can switch speed BETWEEN chunks during an ARQ session
    // to adapt to changing band conditions mid-super-message
    // (operator request 2026-06-08 — drop to Slow if SNR tanks, bump
    // to Turbo if it's clean). The ARQ-toggle stays locked the full
    // session via the periodic poll's canChangeMode; setupJS8 doesn't
    // touch the ARQ button.
    bool const canChangeSpeed = !m_transmitting && !m_tune &&
                                m_txFrameCount == 0 && m_txFrameQueue.isEmpty();
    // [JTTY, operator 2026-10-12] in JTTY MODE every speed button is
    // disabled (the Mode menu is the way back to JS8 mode)
    bool const speedFree = canChangeSpeed && !jttyMode();
#ifdef JS8_ENABLE_JTTY
    if (ui->modeBtnJTTY)   { ui->modeBtnJTTY->blockSignals(true);   ui->modeBtnJTTY->setChecked(m_nSubMode == Varicode::JS8CallJTTY);     ui->modeBtnJTTY->blockSignals(false);   ui->modeBtnJTTY->setEnabled(speedFree); }
#endif
    if (ui->modeBtnNormal) { ui->modeBtnNormal->blockSignals(true); ui->modeBtnNormal->setChecked(m_nSubMode == Varicode::JS8CallNormal); ui->modeBtnNormal->blockSignals(false); ui->modeBtnNormal->setEnabled(speedFree); }
    if (ui->modeBtnFast)   { ui->modeBtnFast->blockSignals(true);   ui->modeBtnFast->setChecked(m_nSubMode == Varicode::JS8CallFast);     ui->modeBtnFast->blockSignals(false);   ui->modeBtnFast->setEnabled(speedFree); }
    if (ui->modeBtnTurbo)  { ui->modeBtnTurbo->blockSignals(true);  ui->modeBtnTurbo->setChecked(m_nSubMode == Varicode::JS8CallTurbo);   ui->modeBtnTurbo->blockSignals(false);  ui->modeBtnTurbo->setEnabled(speedFree); }
    if (ui->modeBtnSlow)   { ui->modeBtnSlow->blockSignals(true);   ui->modeBtnSlow->setChecked(m_nSubMode == Varicode::JS8CallSlow);     ui->modeBtnSlow->blockSignals(false);   ui->modeBtnSlow->setEnabled(speedFree); }
    if (ui->modeBtnFT2)    { ui->modeBtnFT2->blockSignals(true);    ui->modeBtnFT2->setChecked(m_nSubMode == Varicode::JS8CallFT2);       ui->modeBtnFT2->blockSignals(false);    ui->modeBtnFT2->setEnabled(speedFree); }

    updateTextDisplay();
    refreshTextDisplay();
    statusChanged();
}

void UI_Constructor::setFreq(int const n) {
    m_freq = n;
    m_wideGraph->setFreq(n);
    Q_EMIT transmitFrequency(n + m_XIT);
    statusUpdate();
    updateButtonDisplay();
}

void UI_Constructor::on_actionErase_ALL_TXT_triggered() // Erase ALL.TXT
{
    int ret = JS8MessageBox::query_message(
        this, tr("Confirm Erase"),
        tr("Are you sure you want to erase file ALL.TXT?"));
    if (ret == JS8MessageBox::Yes) {
        QFile f{m_config.writeable_data_dir().absoluteFilePath("ALL.TXT")};
        f.remove();
        m_RxLog = 1;
    }
}

void UI_Constructor::on_actionErase_js8call_log_adi_triggered() {
    int ret = JS8MessageBox::query_message(
        this, tr("Confirm Erase"),
        tr("Are you sure you want to erase file js8call_log.adi?"));
    if (ret == JS8MessageBox::Yes) {
        QFile f{
            m_config.writeable_data_dir().absoluteFilePath("js8call_log.adi")};
        f.remove();

        m_logBook.init();
    }
}

void UI_Constructor::on_actionOpen_log_directory_triggered() {
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(m_config.writeable_data_dir().absolutePath()));
}

void UI_Constructor::band_changed() {
    if (m_config.pwrBandTxMemory() && !m_tune) {
        if (m_pwrBandTxMemory.contains(m_lastBand)) {
            ui->outAttenuation->setValue(m_pwrBandTxMemory[m_lastBand].toInt());
        } else {
            m_pwrBandTxMemory[m_lastBand] = ui->outAttenuation->value();
        }
    }
}

void UI_Constructor::enable_DXCC_entity(bool /*on*/) {
    m_logBook.init(); // re-read the log and cty.dat files
    updateGeometry();
}

void UI_Constructor::buildFrequencyMenu(QMenu *menu) {
    auto custom = menu->addAction("Set a Custom Frequency...");

    connect(custom, &QAction::triggered, this, [this]() {
        bool ok = false;
        auto currentFreq = Radio::frequency_MHz_string(dialFrequency());
        QString newFreq =
            QInputDialog::getText(this, tr("Set a Custom Frequency"),
                                  tr("Frequency in MHz:"), QLineEdit::Normal,
                                  currentFreq, &ok)
                .toUpper()
                .trimmed();
        if (!ok) {
            return;
        }

        setRig(Radio::frequency(newFreq, 6));
    });

    menu->addSeparator();

    auto frequencies = m_config.frequencies()->frequency_list();
    std::sort(frequencies.begin(), frequencies.end(),
              [](FrequencyList_v3::Item &a, FrequencyList_v3::Item &b) {
                  return a.frequency_ < b.frequency_;
              });

    foreach (auto f, frequencies) {
        auto freq = Radio::pretty_frequency_MHz_string(f.frequency_);
        auto const &band = m_config.bands()->find(f.frequency_);

        QString description = (f.description_.isEmpty()) ? ""
            : QString(" - %1").arg(f.description_);

        auto a =
            menu->addAction(QString("%1:%2%2%3 MHz%4")
                                .arg(band)
                                .arg(QString(" ").repeated(5 - band.length()))
                                .arg(freq)
                                .arg(description));
        connect(a, &QAction::triggered, this,
                [this, f]() { setRig(f.frequency_); });
    }
}

void UI_Constructor::buildHeartbeatMenu(QMenu *menu) {
    if (m_hbInterval > 0) {
        bool isHailMode = (m_nSubMode == Varicode::JS8CallFT2);
        auto startStop = menu->addAction(ui->hbMacroButton->isChecked()
                                             ? (isHailMode ? "Stop Hailing Timer" : "Stop Heartbeat Timer")
                                             : (isHailMode ? "Start Hailing Timer" : "Start Heartbeat Timer"));
        connect(startStop, &QAction::triggered, this,
                [this]() { ui->hbMacroButton->toggle(); });
        menu->addSeparator();
    }

    buildRepeatMenu(menu, ui->hbMacroButton, false, &m_hbInterval);

    menu->addSeparator();
    auto now = menu->addAction(
        m_nSubMode == Varicode::JS8CallFT2 ? "Send Hailing Message Now" : "Send Heartbeat Now");
    connect(now, &QAction::triggered, this, &UI_Constructor::sendHB);
}

void UI_Constructor::buildCQMenu(QMenu *menu) {
    if (m_cqInterval > 0) {
        auto startStop =
            menu->addAction(ui->cqMacroButton->isChecked() ? "Stop CQ Timer"
                                                           : "Start CQ Timer");
        connect(startStop, &QAction::triggered, this,
                [this]() { ui->cqMacroButton->toggle(); });
        menu->addSeparator();
    }

    buildRepeatMenu(menu, ui->cqMacroButton, true, &m_cqInterval);

    menu->addSeparator();
    auto now = menu->addAction("Send CQ Now");
    connect(now, &QAction::triggered, this, [this]() { sendCQ(false); });
}

void UI_Constructor::buildRepeatMenu(QMenu *menu, QPushButton *button,
                                     bool isLowInterval, int *interval) {
    QList<QPair<QString, int>> items = {
        {"On demand / do not repeat", 0},
        {"Repeat every 1 minute", 1},
        {"Repeat every 5 minutes", 5},
        {"Repeat every 10 minutes", 10},
        {"Repeat every 15 minutes", 15},
        {"Repeat every 30 minutes", 30},
        {"Repeat every 60 minutes", 60},
        {"Repeat every N minutes (Custom Interval)",
         -1}, // this needs to be last because of isSet bool
    };

    if (isLowInterval) {
        items.removeAt(6); // remove the sixty minute interval
        items.removeAt(5); // remove the thirty minute interval
    } else {
        items.removeAt(2); // remove the five minute interval
        items.removeAt(1); // remove the one minute interval
    }

    auto customFormat = QString("Repeat every %1 minutes (Custom Interval)");

    QActionGroup *group = new QActionGroup(menu);

    bool isSet = false;
    foreach (auto pair, items) {
        int minutes = pair.second;
        bool isMatch = *interval == minutes;
        bool isCustom = (minutes == -1 && isSet == false);
        if (isMatch) {
            isSet = true;
        }

        auto text = pair.first;
        if (isCustom) {
            text = QString(customFormat).arg(*interval);
        }

        QAction *action = menu->addAction(text);
        action->setData(minutes);
        action->setCheckable(true);
        action->setChecked(isMatch || isCustom);
        group->addAction(action);

        connect(
            action, &QAction::toggled, this,
            [this, action, customFormat, minutes, interval,
             button](bool checked) {
                int min = minutes;

                if (checked) {

                    if (minutes == -1) {
                        bool ok = false;
                        min =
                            QInputDialog::getInt(this, "Repeat every N minutes",
                                                 "Minutes", 0, 1, 1440, 1, &ok);
                        if (!ok) {
                            return;
                        }
                        action->setText(QString(customFormat).arg(*interval));
                    }

                    *interval = min;

                    if (min > 0) {
                        // force a re-toggle
                        button->setChecked(false);
                    }
                    button->setChecked(min > 0);
                }
            });
    }
}

void UI_Constructor::sendHB() {
    // Build 122: live-state guard for "Pause HAIL when in a QSO".
    // The cancel-on-select path at selectCallsign() can race a queued
    // TxLoop tick — onLoopCancel() doesn't dequeue an already-queued
    // signal, so one HB/HAIL can still fire after the user selects a
    // callsign. Check the current selection here so the guard is the
    // source of truth even when the cancel arrived too late.
    if (m_config.heartbeat_qso_pause() && !callsignSelected().isEmpty())
        return;

    QString mycall = m_config.my_callsign();
    QString mygrid = m_config.my_grid().left(4);

    QStringList parts;
    parts.append(QString("%1:").arg(mycall));

    bool isHail = (m_nSubMode == Varicode::JS8CallFT2);

    if (isHail) {
        parts.clear();
        if (m_config.hail_single_frame()) {
            // Single-frame HAIL: @ALLCALL ACK — 1 directed frame.
            // Faster (3.75s). Relies on sync normalization for decode.
            parts.append(QString("%1: @ALLCALL ACK").arg(mycall));
        } else {
            // Two-frame HAIL: @ALLCALL + grid — directed + data frame.
            // Slower (7.5s) but includes grid and decodes more reliably.
            parts.append(QString("%1: @ALLCALL %2").arg(mycall).arg(mygrid));
        }
    } else {
#if JS8_CUSTOMIZE_HB
        auto hb = m_config.hb_message();
#else
        auto hb = QString{};
#endif
        if (hb.isEmpty()) {
            parts.append("HEARTBEAT");
            parts.append(mygrid);
        } else {
            parts.append(hb);
        }
    }

    QString message = parts.join(" ").trimmed();

    auto f = isHail
        ? findFreeFreqOffset(500, 850, 50)
        : findFreeFreqOffset(500, 1000, 50);

    if (freq() <= 1000) {
        f = freq();
    } else if (m_config.heartbeat_anywhere()) {
        f = -1;
    }

    qWarning() << "[" << (isHail ? "HAIL" : "HB") << "] sending:" << message << "freq=" << f;

    enqueueMessage(isHail ? PriorityHigh : (PriorityLow + 1), message, f, nullptr);
    processTxQueue();
}

void UI_Constructor::sendHeartbeatAck(QString to, int snr, QString extra) {
    // [hbgate 2026-09-04, field: WM8Q acked KB7ITU's HB mid-auto-
    // route, keying inside our own return-silence window] The HB
    // branch in processCommandActivity early-continues BEFORE the
    // common reply gates, so the mode discipline never saw HB acks.
    // Enforce it AT THE EMISSION SITE: no autoreplies during
    // auto-route or an ARQ session -- every caller covered.
#ifdef JS8_ENABLE_JTTY
    // [audit T4 2026-10-14] ...and never in JTTY mode, where JS8 traffic
    // is band activity only (the command loop already refuses it; the
    // emission site holds the rule for every caller).
    if (jttyMode()) {
        qCWarning(mainwindow_js8)
            << "[REPLY-GATE] HB ack suppressed (JTTY mode): to=" << to;
        return;
    }
#endif
    if (m_autoRouteActive ||
        (m_chunkedArq && (m_chunkedArq->hasActiveRxTransfer() ||
                          m_chunkedArq->hasActiveTxSession()))) {
        qCWarning(mainwindow_js8)
            << "[REPLY-GATE] HB ack suppressed (auto-route/ARQ"
            << "active): to=" << to;
        return;
    }
#if JS8_HB_ACK_SNR_CONFIGURABLE
    auto message = m_config.heartbeat_ack_snr()
                       ? QString("%1 SNR %2 %3")
                             .arg(to)
                             .arg(Varicode::formatSNR(snr))
                             .arg(extra)
                             .trimmed()
                       : QString("%1 ACK %2").arg(to).arg(extra).trimmed();
#else
    auto message = QString("%1 HEARTBEAT SNR %2 %3")
                       .arg(to)
                       .arg(Varicode::formatSNR(snr))
                       .arg(extra)
                       .trimmed();
#endif

    auto f =
        m_config.heartbeat_anywhere() ? -1 : findFreeFreqOffset(500, 1000, 50);

    if (m_config.autoreply_confirmation()) {
        confirmThenEnqueueMessage(
            90, PriorityLow + 1, message, f, [this]() { processTxQueue(); },
            /*autoReply=*/true);
    } else {
        enqueueMessage(PriorityLow + 1, message, f, nullptr,
                       /*autoReply=*/true);
        processTxQueue();
    }
}

void UI_Constructor::on_hbMacroButton_toggled(bool checked) {
    qWarning() << "[HAIL-DIAG] hbMacroButton toggled:" << checked
               << "interval=" << m_hbInterval
               << "loopActive=" << m_hb_loop->isActive();
    if (checked) {
        // only clear callsign if we do not allow hbs while in qso
        if (m_config.heartbeat_qso_pause()) {
            clearCallsignSelected();
        }

        if (m_hbInterval) {
            if (!m_hb_loop->isActive()) {
                qWarning() << "[HAIL-DIAG] starting loop, period="
                           << m_hbInterval << "min";
                m_hb_loop->onTxLoopPeriodChangeStart(m_hbInterval *
                                                     (qint64)60000);
            }
        } else {
            qWarning() << "[HAIL-DIAG] single-shot send (no loop)";
            m_hb_loop->onLoopCancel();
            // Heartbeat, but not in a loop.
            sendHB();

            // make this button emulate a single press button
            ui->hbMacroButton->setChecked(false);
        }
    } else {
        if (m_hb_loop->isActive() && m_hbButtonIsLongterm) {
            qWarning() << "[HAIL-DIAG] loop cancelled: button unchecked (longterm)";
            m_hb_loop->onLoopCancel();
        }
    }
    qCDebug(mainwindow_js8)
        << "updateHBButtonDisplay called via on_hbMacroButton_toggled";
    updateHBButtonDisplay();
}

void UI_Constructor::on_hbMacroButton_clicked() {}

void UI_Constructor::sendCQ(bool repeat) {
    // Build 122: same live-state guard as sendHB. Same queued-tick race.
    if (m_config.heartbeat_qso_pause() && !callsignSelected().isEmpty())
        return;
    // [hbgate 2026-09-04] Mode discipline at the emission site,
    // third enumerated source (HB ack, HB beacon, CQ): no scheduled
    // CQ during auto-route or an ARQ session.
    if (m_autoRouteActive ||
        (m_chunkedArq && (m_chunkedArq->hasActiveRxTransfer() ||
                          m_chunkedArq->hasActiveTxSession()))) {
        return;
    }

    if (!repeat && m_cq_loop->isActive()) {
        qCDebug(mainwindow_js8) << "Cancel CQ loop on single-shot CQ";
        m_cq_loop->onLoopCancel();
    }
    if (!repeat && m_hb_loop->isActive()) {
        qCDebug(mainwindow_js8) << "Cancel HB loop on single-shot CQ";
        m_hb_loop->onLoopCancel();
    }

    QString message;
    message = m_config.cq_message();
    if (message.isEmpty())
        message = QString("CQ CQ CQ %1").arg(m_config.my_grid().left(4)).trimmed();

    clearCallsignSelected();

#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] On a JTTY frequency the CQ comes from the
    // same template as on a JS8 frequency; it REPLACES whatever is in
    // the outgoing box.
    if (jttyMode()) {
        // [audit T1, operator 2026-10-14] JTTY mode sends the CQ as
        // typed, with no "MYCALL:" prefix, so a template without our
        // call went out with no identification ("CQ CQ CQ EM12"). When
        // the Settings CQ names neither <MYCALL> nor the call itself,
        // JTTY mode uses "CQ <MYCALL> <MYGRID4>" -- the form WSJT-X's
        // spot rule and our own sender rule read (second word = the
        // sender). Otherwise the Settings CQ as it is. JS8 mode always
        // uses the Settings CQ (below).
        {
            QString const mycall = m_config.my_callsign().trimmed();
            bool const namesMe =
                message.contains(QStringLiteral("<MYCALL>"), Qt::CaseInsensitive) ||
                (!mycall.isEmpty() &&
                 message.toUpper()
                     .split(QRegularExpression(QStringLiteral("[^A-Z0-9/]+")),
                            Qt::SkipEmptyParts)
                     .contains(mycall.toUpper()));
            if (!namesMe)
                message = QStringLiteral("CQ <MYCALL> <MYGRID4>");
        }
        addMessageText(replaceMacros(message, buildMacroValues(), true),
                       /*clear=*/true);
        if (repeat || m_config.transmit_directed())
            toggleTx(true);
        return;
    }
#endif
    addMessageText(replaceMacros(message, buildMacroValues(), true));

    if (repeat || m_config.transmit_directed())
        toggleTx(true);
}

void UI_Constructor::on_cqMacroButton_toggled(bool checked) {
    qCDebug(mainwindow_js8) << "on_cqMacroButton_toggled(" << checked << ")";
    if (checked) {
        // Build 122: gate clear-on-enable on the heartbeat_qso_pause
        // setting so CQ button matches HB button policy (HB does the
        // same conditional clear at on_hbMacroButton_toggled). Prior
        // CQ behavior was to clear unconditionally, inconsistent with
        // the setting label.
        if (m_config.heartbeat_qso_pause())
            clearCallsignSelected();

        if (m_cqInterval) {
            qCDebug(mainwindow_js8)
                << "Starting CQ loop from on_cqMacroButton_toggled()";
            m_cq_loop->onTxLoopPeriodChangeStart(m_cqInterval * (qint64)60000);
        } else {
            qCDebug(mainwindow_js8)
                << "Sending single CQ from on_cqMacroButton_toggled()";
            m_cq_loop->onLoopCancel();
            sendCQ(false);

            // make this button emulate a single press button
            ui->cqMacroButton->setChecked(false);
        }
    } else {
        if (m_cq_loop->isActive() && m_cqButtonIsLongterm) {
            qCDebug(mainwindow_js8)
                << "Stopping CQ loop from on_cqMacroButton_toggled()";
            m_cq_loop->onLoopCancel();
        }
    }
    qCDebug(mainwindow_js8)
        << "updateCQButtonDisplay called via on_cqMacroButton_toggled";
    updateCQButtonDisplay();
}

void UI_Constructor::on_cqMacroButton_clicked() {
}

void UI_Constructor::on_replyMacroButton_clicked() {
    QString call = callsignSelected();
    if (call.isEmpty()) {
        return;
    }

    auto message = m_config.reply_message();
    message = replaceMacros(message, buildMacroValues(), true);
#ifdef JS8_ENABLE_JTTY
    if (jttyPlaceMacro(message)) return;
#endif
    addMessageText(QString("%1 %2").arg(call).arg(message));

    if (m_config.transmit_directed())
        toggleTx(true);
}

void UI_Constructor::on_snrMacroButton_clicked() {
    QString call = callsignSelected();
    if (call.isEmpty()) {
        return;
    }

#ifdef JS8_ENABLE_JTTY
    if (jttyMode()) {
        // [audit T5] the station's own signal (jttyStationSnr)
        int snr = 0;
        if (!jttyStationSnr(call, &snr)) return;
        jttyPlaceMacro(QStringLiteral("SNR %1").arg(Varicode::formatSNR(snr)));
        return;
    }
#endif
    auto now = DriftingDateTime::currentDateTimeUtc();
    int callsignAging = m_config.callsign_aging();
    int reading = 0;
    bool have = false;
    if (m_callActivity.contains(call)) {
        auto const cd = m_callActivity[call];
        if (!callsignAging || cd.utcTimestamp.secsTo(now) / 60 < callsignAging) {
            reading = cd.snr;
            have = true;
        }
    }
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-25, 03:48:35Z: SNR "appears to not work" on 7.078
    // in JS8 mode -- the selection was a JTTY row (KD8VAX), which lives in
    // the JTTY lists, so the JS8 list had nothing and the click did nothing]
    // "In JS8 mode, the SNR goes out in JS8 format regardless of the speed,
    // simply use the current speed": the station's JTTY reading, the same
    // one JTTY mode uses (jttyStationSnr), in the JS8 reply below.
    if (!have) have = jttyStationSnr(call, &reading);
#endif
    if (!have) return;

    auto snr = Varicode::formatSNR(reading);

    addMessageText(QString("%1 SNR %2").arg(call).arg(snr));

    if (m_config.transmit_directed())
        toggleTx(true);
}

void UI_Constructor::on_infoMacroButton_clicked() {
    QString info = m_config.my_info();
    if (info.isEmpty()) {
        return;
    }

    QString const infoText =
        QString("INFO %1").arg(replaceMacros(info, buildMacroValues(), true));
#ifdef JS8_ENABLE_JTTY
    if (jttyPlaceMacro(infoText)) return;
#endif
    addMessageText(infoText);

    if (m_config.transmit_directed())
        toggleTx(true);
}

void UI_Constructor::on_statusMacroButton_clicked() {
    QString status = m_config.my_status();
    if (status.isEmpty()) {
        return;
    }

    QString const statusText = QString("STATUS %1")
                       .arg(replaceMacros(status, buildMacroValues(), true));
#ifdef JS8_ENABLE_JTTY
    if (jttyPlaceMacro(statusText)) return;
#endif
    addMessageText(statusText);

    if (m_config.transmit_directed())
        toggleTx(true);
}

void UI_Constructor::on_typingMacroButton_clicked() {
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] In JTTY mode this button is "TU 73": placed
    // like REPLY and SNR (appended after the address when present,
    // bare otherwise).
    if (jttyPlaceMacro(QStringLiteral("TU 73"))) return;
#endif
    // TYPING... should send without callsign prefix
    m_config.set_avoid_forced_identify(true);

    addMessageText(QString("TYPING..."));

    if (m_config.transmit_directed())
        toggleTx(true);
}

// [BUILD 331-visibleHail] "Send Visible Hail" menu action handler.
// Two-cycle sequence: bolt frame (Hellschreiber-style ⚡ raster),
// one silent cycle gap, then standard Subspace HAIL message
// (`<mycall>: @ALLCALL ACK`). The visible bolt + the encoded ID
// together announce the operator to BOTH waterfall-watchers AND
// decoder-running peers.
//
// Chain step 1 runs here (bolt TX). Chain step 2 (the HAIL TX) is
// scheduled in the ft2WaveformDone handler when it sees the
// m_visibleHailPendingHail flag set.
// [BUILD 336 TODO #87] Restore the operator's original mode speed
// after a REMOTE-triggered AVHAIL? sequence. Deferred 500 ms
// (symmetric with the trigger's switch-to-Subspace delay) so the
// mode change never lands inside stopTx teardown. No-op when no
// restore is pending (manual menu hails).
void UI_Constructor::restoreVisibleHailSubmodeIfPending() {
    if (m_visibleHailRestoreSubmode < 0)
        return;
    int const restoreTo = m_visibleHailRestoreSubmode;
    m_visibleHailRestoreSubmode = -1;
    qWarning() << "[FT2-TX] Visible Hail: restoring original submode"
               << restoreTo;
    // [BUILD 341.2 restoreRetry] Same one-shot-loss trap as the ARQ
    // submode restore: if a TX is active when the deferred setSubmode
    // fires, it's BLOCKED and the mode is stuck. Self-re-arming timer
    // retries until the TX machinery is quiet (every TX ends, so this
    // converges).
    QPointer<UI_Constructor> const self(this);
    auto const retry = std::make_shared<std::function<void()>>();
    *retry = [self, restoreTo, retry]() {
        if (!self) return;
        if (self->m_transmitting || self->m_txFrameCount > 0 ||
            !self->m_txFrameQueue.isEmpty()) {
            qWarning() << "[FT2-TX] Visible Hail: submode restore "
                          "deferred again (TX active)";
            QTimer::singleShot(500, self, *retry);
            return;
        }
        self->setSubmode(restoreTo);
    };
    QTimer::singleShot(500, this, *retry);
}

// [BUILD 336] Click-to-call seed. Overwritable box states: empty, a
// bare callsign, or "<call> <greeting>" (this feature's own seed —
// repeated clicks switch stations). Anything else is a real draft and
// is never clobbered. Any selected callsign is CLEARED before seeding
// (selection is not a guard — guarding on it silently ate clicks).
UI_Constructor::GreetingSeedResult
UI_Constructor::trySeedOutgoingGreeting(QString const &call,
                                        bool const force) {
    bool compound = false;
    if (!Varicode::isValidCallsign(call.trimmed(), &compound)) {
        qWarning() << "[SEED-GREETING] ignored, not a valid callsign:"
                   << call;
        return GreetingSeedResult::InvalidCall;
    }
    // The ARQ session/negotiation lock outranks even a forced seed —
    // the box belongs to the protocol layer while locked.
    if (m_arqBoxLocked) {
        qWarning() << "[SEED-GREETING] suppressed, ARQ box lock active";
        return GreetingSeedResult::DraftBlocked;
    }
    // [operator 2026-10-16] In JTTY MODE the seed is the JTTY address and
    // the default reply: "<CALL> <MYCALL> <reply>" (the Reply button's
    // text), never the JS8 standard greeting.
    bool jtty = false;
#ifdef JS8_ENABLE_JTTY
    jtty = jttyMode();
#endif
    QString const mycall = m_config.my_callsign().trimmed();
    QString const greeting =
        replaceMacros(jtty ? m_config.reply_message()
                           : m_config.standard_greeting(),
                      buildMacroValues(), true).trimmed();
    QString probe = ui->extFreeTextMsgEdit->toPlainText().trimmed();
    if (!greeting.isEmpty() && probe.endsWith(greeting)) {
        probe = probe.chopped(greeting.size()).trimmed();
    }
    // the JTTY seed carries our call after theirs: an earlier seed is
    // still this feature's own text, overwritable
    if (jtty && probe.endsWith(QLatin1Char(' ') + mycall, Qt::CaseInsensitive))
        probe = probe.chopped(mycall.size() + 1).trimmed();
    bool probeCompound = false;
    if (!force && !probe.isEmpty() &&
        !Varicode::isValidCallsign(probe, &probeCompound)) {
        qWarning() << "[SEED-GREETING] suppressed, outgoing box has"
                      " draft text";
        return GreetingSeedResult::DraftBlocked;
    }
    clearSelection();
    QString seeded = call.trimmed();
    if (jtty) seeded += QLatin1Char(' ') + mycall;
    if (!greeting.isEmpty()) {
        seeded += QLatin1Char(' ') + greeting;
    }
    ui->extFreeTextMsgEdit->setPlainText(seeded);
    auto cursor = ui->extFreeTextMsgEdit->textCursor();
    cursor.movePosition(QTextCursor::End);
    ui->extFreeTextMsgEdit->setTextCursor(cursor);
    qWarning() << "[SEED-GREETING] created outgoing message for"
               << call;
    return GreetingSeedResult::Seeded;
}

void UI_Constructor::on_sendVisibleHailAction_triggered() {
    if (!m_modulator) {
        restoreVisibleHailSubmodeIfPending();
        return;
    }
    if (m_nSubMode != Varicode::JS8CallFT2) {
        JS8MessageBox::information_message(
            this, QStringLiteral("Subspace required"),
            QStringLiteral("Audio-Visual HAIL transmits in Subspace "
                           "mode. Switch to ⚡ first."));
        return;
    }
    if (m_transmitting || m_tune) {
        // A remote-triggered hail that can't fire must still put the
        // mode speed back — don't leave the receiver parked in
        // Subspace with no hail sent.
        restoreVisibleHailSubmodeIfPending();
        return;  // ignore if already TX-ing
    }
    // [BUILD 331+ avHailNoPeerGate] AV HAIL is a broadcast HAIL
    // (`<mycall>: @ALLCALL ACK`) plus two diag epilog frames — it
    // does NOT address a specific peer. Fires regardless of what's
    // selected in Call Activity (or nothing at all). Earlier group /
    // @ALLCALL gate + "Select a call sign" dialog removed.

    QString const myCallUp = m_config.my_callsign().trimmed().toUpper();
    QString const hailText =
        myCallUp + QStringLiteral(": @ALLCALL ACK");

    // [BUILD 331-visHailEpi2] Andy 2026-06-19: NO initial bolt. The
    // sequence is HAIL → diag1 → diag2 (back-to-back). The standard
    // encoded HAIL goes first so the encoded ID gets out BEFORE the
    // visual diag lines that follow it on the waterfall.
    //
    // [BUILD 336 TODO #94] Single-TX composite: guiUpdate's FT2
    // tone-gen block sees m_visibleHailActive, appends both diag
    // bolts to the encoded HAIL waveform, and stages the composite
    // via the Modulator full-frame override — the whole sequence
    // plays under ONE PTT cycle. No per-frame re-key, no chain state
    // machine.
    if (ui->extFreeTextMsgEdit) {
        ui->extFreeTextMsgEdit->setPlainText(hailText);
    }
    qWarning() << "[FT2-TX] Visible Hail: single-TX composite armed,"
               << "HAIL =" << hailText;

    m_visibleHailActive = true;

    toggleTx(true);
}

// [BUILD 298] "Send using ARQ" menu action handler. Replaces the
// standalone ARQ-toggle button. Each invocation: validate peer, enable
// the internal ARQ-on flag, fire the normal Send path, and arrange for
// ARQ to disable on sendComplete / sendFailed. There is no persistent
// "ARQ-on" state — ARQ is opt-in per-message via this action.
void UI_Constructor::on_sendUsingArqAction_triggered() {
    if (!m_chunkedArq) {
        JS8MessageBox::warning_message(
            this, QStringLiteral("ARQ unavailable"),
            QStringLiteral("Chunked-ARQ manager is not initialized; "
                           "cannot send via ARQ."));
        return;
    }
    if (!ui->actionModeReplicatorProtocol) {
        return;  // shouldn't happen in practice
    }
    // Validate text & peer using the existing gate logic. The menu
    // item enable state mirrors this; the runtime check here is a
    // belt-and-suspenders against keyboard-driven activation when
    // the menu refresh hasn't caught up.
    QString const txText = ui->extFreeTextMsgEdit
        ? ui->extFreeTextMsgEdit->toPlainText() : QString();
    if (txText.trimmed().isEmpty()) {
        JS8MessageBox::information_message(
            this, QStringLiteral("Nothing to send"),
            QStringLiteral("Type a message in the outgoing box first."));
        return;
    }
    ArqGateState const gate = evaluateArqGateForText(txText);
    if (gate == ArqGateState::NotArmed_NoPeer) {
        // [BUILD 314] Mirror of the file-send "Select a peer" dialog
        // (mainwindow.cpp:6042) — explain how to pick a call sign so
        // ARQ can target a single station.
        JS8MessageBox::information_message(
            this,
            QStringLiteral("Select a call sign"),
            QStringLiteral("ARQ needs a single call sign to ACK — "
                           "pick one from Call Activity or type it "
                           "as the first word in the outgoing box. "
                           "Group targets (@ALLCALL, @PUBLIC, custom "
                           "groups) are not supported because the "
                           "protocol needs a single station to ACK."));
        return;
    }
    if (gate != ArqGateState::Armed) {
        JS8MessageBox::information_message(
            this, QStringLiteral("Cannot send via ARQ"),
            QStringLiteral("This message looks like a JS8 directed "
                           "command, which ARQ does not wrap."));
        return;
    }

    // Enable ARQ for this send. The toggle handler at
    // on_actionModeReplicatorProtocol_toggled propagates to
    // ChunkedArq::Manager + Modulator via setArqEnabled / setArqRelax.
    if (!ui->actionModeReplicatorProtocol->isChecked()) {
        ui->actionModeReplicatorProtocol->setChecked(true);
        qCWarning(chunkedarq_js8)
            << "[ARQ-MENU] Send-using-ARQ: enabled ARQ for this send; "
               "will disable on sendComplete / sendFailed";
    }
    // Mark this as a "menu-initiated ARQ text send" so the next
    // chunked send's terminal event (sendComplete or sendFailed)
    // disables ARQ. msgId is captured after the normal Send path
    // dispatches via ChunkedArq's wrapText hook — see
    // onChunkedSendComplete / onChunkedSendFailed for the match.
    // Setting to -1 means "next send from this menu, msgId unknown
    // yet"; the hook captures it on first emit.
    m_arqTextSendMsgId = -1;

    // Fire the normal Send path. The chunked-ARQ wrapping happens
    // automatically inside the TX pipeline because ARQ is now on.
    toggleTx(true);
}

// [FILE-XFER 2026-06-16 build 276] Send-File button — Phase 1 entry
// point for ARQ file transfer. Pick a local file ≤ 30 KB → build the
// wire body (header b32 + payload b32) → hand to ChunkedArq, which
// chunks + ACKs + retries via the existing protocol.
// [BUILD 338] Pre-flight peer resolution shared by "Send file…" and
// "Send web link (URL)…". Shows the operator dialogs itself; an
// empty return means abort.
QString UI_Constructor::resolveArqFilePeer() {
    // Pre-flight gates. [FILE-XFER build 282] ARQ is no longer a
    // pre-flight bail — it auto-enables for the transfer (and
    // restores to its prior state on sendComplete / sendFailed). We
    // still need m_chunkedArq + the action object to exist for the
    // toggle path below.
    if (!m_chunkedArq) {
        JS8MessageBox::warning_message(
            this, QStringLiteral("ARQ unavailable"),
            QStringLiteral("Chunked-ARQ manager is not initialized; "
                           "cannot send file."));
        return {};
    }
    // [BUILD 341 sendPeer] THE shared effective-peer rule (same
    // function as the enable gate and the startTx ARQ intercept):
    // selected INDIVIDUAL callsign wins; a selected @group falls
    // back to the text's own leading-callsign addressee.
    QString const peer = ChunkedArq::effectivePeer(
        callsignSelected(), ui->extFreeTextMsgEdit->toPlainText());
    if (peer.isEmpty()) {
        JS8MessageBox::information_message(
            this,
            QStringLiteral("Select a call sign"),
            QStringLiteral("File transfer requires that a "
                           "callsign is selected — pick one from Call Activity "
                           "or type it as the first word in the "
                           "outgoing box. Group targets (@ALLCALL, "
                           "@PUBLIC, custom groups) are not "
                           "supported because the protocol needs a "
                           "single station to ACK."));
        return {};
    }
    // [BUILD 341.1 clearBox] Peer is resolved — the box text (often
    // just the callsign) has served its purpose. CLEAR IT NOW, before
    // any file/URL dialog (Andy 2026-07-18). Leftover text deadlocked
    // the transfer: the parked negotiation's capLock made the box
    // read-only WITH the text still in it, processTxQueue refuses to
    // dequeue the QUERY while the box is non-empty, the ARQ manager's
    // txIdleCheck never reports idle — and the operator couldn't
    // delete the text (read-only), leaving Halt as the only exit.
    ui->extFreeTextMsgEdit->clear();
    return peer;
}

// [ICS213] See ICS213Dialog.h. Peer resolved up front (same flow as
// Send file); the dialog is MODELESS so RX/operation continue while
// composing — the draft autosave covers interrupts.
void UI_Constructor::on_sendIcs213FormAction_triggered() {
    QString const peer = resolveArqFilePeer();
    if (peer.isEmpty())
        return;
    // [autoreplynudge 2026-09-28, operator ruling] An ICS-213 is a
    // request that expects an answer, and the answer comes back as an
    // inbound ARQ file transfer. With auto-reply off this station
    // acknowledges no inbound transfer, so the form would go out and
    // the reply could never arrive. Stop it HERE, before anything is
    // transmitted, rather than let the operator discover it after the
    // fact (operator, 2026-09-28: "we don't allow it to start unless
    // auto-reply is enabled, a dialog asks to do exactly that").
    // This prompt is not in the ARQ window, so it carries none of the
    // #212 focus risk the other two do.
    if (!ui->actionModeAutoreply->isChecked()) {
        auto *box = new QMessageBox(this);
        box->setWindowTitle(QStringLiteral("ICS-213 form not sent"));
        box->setText(
            QStringLiteral(
                "An ICS-213 form expects a reply, and the reply arrives "
                "as a file transfer.\n\n"
                "Auto-reply is turned off, so this station would not "
                "acknowledge that reply and it could never be "
                "received.\n\n"
                "Enable auto-reply and open the form?"));
        box->setIcon(QMessageBox::Question);
        // [autoreplynudge 2026-09-28] Same two ways to say yes as the
        // other prompt, for the same reason: the toggle is not
        // persisted, so a session-only yes brings this dialog straight
        // back next time the operator sends a form.
        // [yesorder 2026-09-28] Same one-role-group trick as the other
        // prompt, so the order is identical on every OS.
        auto *sessionBtn = box->addButton(tr("Yes, for this session only"),
                                          QMessageBox::ActionRole);
        auto *alwaysBtn =
            box->addButton(tr("Yes, for every session (recommended)"),
                           QMessageBox::ActionRole);
        auto *noBtn = box->addButton(tr("No"), QMessageBox::ActionRole);
        QString const yesTip = QStringLiteral(
        "'Yes, for every session' is recommended.\n"
        "('Session' means: 'From program startup until you exit "
        "the program')");
        sessionBtn->setToolTip(yesTip);
        alwaysBtn->setToolTip(yesTip);
        box->setDefaultButton(noBtn);
        box->setEscapeButton(noBtn);
        box->setAttribute(Qt::WA_DeleteOnClose);
        // [nopreaccept 2026-09-29, operator ruling] This yes turns
        // auto-reply on and NOTHING ELSE. It deliberately does NOT
        // pre-accept the addressee's incoming transfer, unlike the other
        // two enable prompts.
        // WHY THE DIFFERENCE: those two name the station whose transfer
        // is arriving right then, and the acceptance box would land
        // seconds later about that same transfer -- one transfer, one
        // question. Here the reply is human-paced, minutes or longer,
        // and nothing identifies it in advance, so a pre-acceptance is
        // not a permission for the reply at all: it is a blanket
        // permission for that station until something clears it. It then
        // helps where it was not meant to (an unrelated transfer soon
        // after sails through) and misses where it was (anything
        // multi-part arriving from that station in the gap ends a
        // session, which clears the record, and the reply gets the box
        // anyway).
        // Turning auto-reply on is what made the reply receivable in the
        // first place; skipping a confirmation the operator switched on
        // deliberately is not this dialog's to give away.
        QPointer<UI_Constructor> const self(this);
        connect(box, &QMessageBox::finished, this,
                [self, box, sessionBtn, alwaysBtn](int) {
            if (!self) return;
            auto const *clicked = box->clickedButton();
            if (clicked != sessionBtn && clicked != alwaysBtn)
                return;
            if (clicked == alwaysBtn)
                self->m_config.set_autoreply_on_at_startup(true);
            self->ui->actionModeAutoreply->setChecked(true);
            self->on_sendIcs213FormAction_triggered();  // now it passes
        });
        box->show();
        return;
    }
    if (m_ics213Dialog) { // single instance
        m_ics213Dialog->raise();
        m_ics213Dialog->activateWindow();
        return;
    }
    auto *dlg = new ICS213Dialog(
        m_settings, m_config.my_callsign(),
        QDir{FileTransfer::receiveDirectory()},
        [this](int const chars) {
            // Rough transfer estimate at the current speed: ~10
            // payload chars per frame plus handshake overhead.
            double const period =
                JS8::Submode::periodMS(m_nSubMode) / 1000.0;
            return (std::ceil(chars / 10.0) + 6.0) * period;
        },
        this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_ics213Dialog = dlg;
    connect(dlg, &QObject::destroyed, this,
            [this]() { syncIcs213ArqGate(); });
    connect(dlg, &ICS213Dialog::sendRequested, this,
            [this, peer](QString const &path, QString const &sparse) {
                startFileTransferViaArq(path, peer,
                                        /*requireLevel2=*/true, sparse);
            });
    syncIcs213ArqGate(); // disables the menu item; seeds dialog busy state
    dlg->show();
    dlg->raise();
}

void UI_Constructor::on_sendFileButton_clicked() {
    QString const peer = resolveArqFilePeer();
    if (peer.isEmpty()) return;

    // [ICS213-era 2026-08-18] Default = the FILE STORAGE folder;
    // the last folder the operator picked from persists as the new
    // default, falling back to storage if it no longer exists.
    QString startDir;
    {
        SettingsGroup g{m_settings, "FileTransfer"};
        startDir = m_settings
                       ->value("SendFileLastDir",
                               FileTransfer::receiveDirectory())
                       .toString();
    }
    if (startDir.isEmpty() || !QDir{startDir}.exists())
        startDir = FileTransfer::receiveDirectory();
    QString const filePath = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Pick a file to send via ARQ"),
        startDir,
        QStringLiteral("Any file (*)"));
    if (filePath.isEmpty()) return;  // user cancelled
    {
        SettingsGroup g{m_settings, "FileTransfer"};
        m_settings->setValue("SendFileLastDir",
                             QFileInfo{filePath}.absolutePath());
    }

    startFileTransferViaArq(filePath, peer);
}

// [BUILD 338] "Send web link (URL)…" — prompt for a URL, wrap it in
// link.txt, and send it via the normal ARQ file-transfer pipeline.
// The receiver's file dialog renders it as a clickable link (#95).
void UI_Constructor::on_sendWebLinkAction_triggered() {
    QString const peer = resolveArqFilePeer();
    if (peer.isEmpty()) return;

    // [BUILD 341 linkCase] Validate INSIDE the entry loop: a rejected
    // URL re-opens the dialog pre-filled with what the operator typed
    // so it can be edited, not retyped. And the URL is used EXACTLY
    // as entered — no QUrl::fromUserInput round-trip. QUrl normalizes
    // (scheme/host lowercasing, percent-encoding fixups), and URL
    // paths / shortener IDs / signed query tokens are case-sensitive:
    // the peer must receive a byte-exact copy.
    QString entered;
    for (;;) {
        bool ok = false;
        entered = QInputDialog::getText(
            this, tr("Send web link (URL)"),
            tr("Paste the web link to send to %1:\n"
               "(must start with 'http://' or 'https://')").arg(peer),
            QLineEdit::Normal, entered, &ok).trimmed();
        if (!ok) return;  // user cancelled
        if (FileTransfer::isValidLinkUrl(entered)) break;
        JS8MessageBox::warning_message(
            this, QStringLiteral("Not a web link"),
            QStringLiteral("\"%1\" doesn't start with 'http://' or "
                           "'https://' (or contains spaces). "
                           "Edit the link and try again.")
                .arg(entered));
    }

    // [BUILD 340] Native link form (L/V1) for level >= 2 peers — no
    // file wrapper, no save dialog at the far end, typically ONE data
    // chunk. Level-1 peers get the legacy link.txt file transfer.
    // Unknown capability parks on the same auto-query state machine.
    sendWebLink(entered, peer);
}

// [2026-07-23 negophase] Negotiation phase entry/exit — see the
// declarations in mainwindow.h and ChunkedArq::beginNegotiation().
// Each of these moves the parked payload AND the session phase
// together; that pairing is the whole point.
void UI_Constructor::beginCapabilityNegotiation(QString const &peer,
                                                QString const &filePath,
                                                QString const &linkUrl,
                                                bool const requireLevel2,
                                                QString const &formSparsePath) {
    m_pendingFilePath = filePath;
    m_pendingLinkUrl = linkUrl;
    m_pendingFilePeer = peer;
    m_pendingRequiresV2 = requireLevel2;
    m_pendingFormSparsePath = formSparsePath;
    m_capQueryRetries = 0;
    if (m_chunkedArq) m_chunkedArq->beginNegotiation(peer);
    // Locks/banner key off the session phase; refresh them now rather
    // than waiting for the next guiUpdate tick, so the control surface
    // is already dead when the operator's hand is still on the mouse.
    updateButtonDisplay();
    refreshOutgoingPlaceholder();
}

bool UI_Constructor::takeCapabilityNegotiation(QString *filePath,
                                               QString *linkUrl,
                                               QString *peer,
                                               bool const keepPhaseOpen) {
    if (!capabilityNegotiationPending()) return false;
    if (filePath) *filePath = m_pendingFilePath;
    if (linkUrl)  *linkUrl  = m_pendingLinkUrl;
    if (peer)     *peer     = m_pendingFilePeer;
    m_pendingFilePath.clear();
    m_pendingLinkUrl.clear();
    m_pendingFilePeer.clear();
    m_pendingRequiresV2 = false;
    m_pendingFormSparsePath.clear();
    ++m_capQueryGen;
    if (!keepPhaseOpen && m_chunkedArq) m_chunkedArq->endNegotiation();
    return true;
}

void UI_Constructor::endCapabilityNegotiationPhase() {
    if (m_chunkedArq) m_chunkedArq->endNegotiation();
    updateButtonDisplay();
    refreshOutgoingPlaceholder();
}

void UI_Constructor::abortCapabilityNegotiation(char const *why) {
    if (!capabilityNegotiationPending()) {
        // Phase may still be open with no payload only if something
        // cleared the fields directly — belt and braces.
        if (m_chunkedArq) m_chunkedArq->endNegotiation();
        return;
    }
    qCWarning(chunkedarq_js8)
        << "[FT-TX] pending file/link transfer aborted:" << why
        << "(was awaiting capability reply from" << m_pendingFilePeer
        << ")";
    m_pendingFilePath.clear();
    m_pendingLinkUrl.clear();
    m_pendingFilePeer.clear();
    m_pendingRequiresV2 = false;
    m_pendingFormSparsePath.clear();
    ++m_capQueryGen;
    if (m_chunkedArq) m_chunkedArq->endNegotiation();
    updateButtonDisplay();
    refreshOutgoingPlaceholder();
}

// [BUILD 338] Transfer pipeline from a file path onward — everything
// "Send file…" did after its file picker.
// [#161 querycall] Parse OUR just-transmitted message for a
// QUERY CALL and arm the pending state. Forms:
//   "KJ7VWV QUERY CALL W1AW?"            direct, hops=1
//   "AC7WY> KJ7VWV QUERY CALL W1AW?"     relayed, askee=LAST head,
//                                        hops = head count
//   "@ALLCALL QUERY CALL W1AW?"          wildcard askee
void UI_Constructor::captureOutgoingCallQuery(QString const &sentMsg) {
    QString msg = sentMsg.toUpper().simplified();
    // [#178] SAY WHAT ARRIVED. The fix for the prefix and the frame
    // both looked correct on the page and the harvest still did not
    // arm, so this stops the guessing: one line per finished
    // transmission naming exactly what this function was handed.
    qCWarning(chunkedarq_js8)
        << "[QCALL] capture saw:" << msg;
    // STRIP OUR OWN CALLSIGN PREFIX. Everything we transmit carries
    // "<MYCALL>: " in front, and the pattern below is anchored at ^,
    // so it matched nothing we have ever actually sent:
    //
    //   "WM8Q: @ALLCALL QUERY CALL KP4GBF?"  -> no match
    //   "@ALLCALL QUERY CALL KP4GBF?"        -> match
    //
    // Anchoring is right -- un-anchoring would match mid-string in
    // forms nobody has enumerated -- so the prefix comes off instead,
    // the same way the RX side treats d.text as the BODY only.
    static QRegularExpression const kSelfPrefixRe{
        QStringLiteral(R"(^[A-Z0-9/]+:\s*)")};
    if (auto const pm = kSelfPrefixRe.match(msg); pm.hasMatch())
        msg = msg.mid(pm.capturedLength()).trimmed();
    // Both relay grammars: heads with a bare final addressee
    // ("A> B QUERY CALL X?") and heads-only with a trailing '>'
    // ("A>B> QUERY CALL X?" — last head is the executor). The
    // literal "QUERY CALL" after the optional askee keeps the
    // command word out of the askee capture.
    static QRegularExpression const kQueryRe{QStringLiteral(
        R"(^(?<heads>(?:[A-Z0-9/]+>\s*)*)(?:(?<askee>@?[A-Z0-9/]+)\s+)?QUERY CALL\s+(?<target>[A-Z0-9/]+)\??)")};
    auto const m = kQueryRe.match(msg);
    if (!m.hasMatch()) {
        if (msg.contains(QStringLiteral("QUERY CALL")))
            qCWarning(chunkedarq_js8)
                << "[QCALL] HAS 'QUERY CALL' BUT DID NOT MATCH:" << msg;
        return;
    }
    QString askee = m.captured(QStringLiteral("askee"));
    QStringList const heads =
        m.captured(QStringLiteral("heads"))
            .simplified()
            .split(QLatin1Char('>'), Qt::SkipEmptyParts);
    // Outbound legs = every head plus the final leg when the askee
    // is a separate token. The reply retraces the same count.
    int hops = heads.size() + (askee.isEmpty() ? 0 : 1);
    if (askee.isEmpty()) {
        if (heads.isEmpty())
            return; // bare "QUERY CALL X?" — no addressee, not ours
        askee = heads.last().trimmed();
    }
    if (hops < 1)
        hops = 1;
    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    // Lazy prune of expired entries while we're here.
    for (auto it = m_pendingCallQueries.begin();
         it != m_pendingCallQueries.end();) {
        if (now - it->sentMs > kQCallReplyWindowMs)
            it = m_pendingCallQueries.erase(it);
        else
            ++it;
    }
    // [groupbind] append; newest last. A repeat of the same (askee,
    // target) replaces its older entry so the list never holds two.
    QString const targetUp =
        m.captured(QStringLiteral("target")).toUpper();
    for (auto it = m_pendingCallQueries.begin();
         it != m_pendingCallQueries.end();) {
        if (it->askee == askee.toUpper() && it->target == targetUp)
            it = m_pendingCallQueries.erase(it);
        else
            ++it;
    }
    m_pendingCallQueries.append(
        PendingCallQuery{askee.toUpper(), targetUp, hops, now});
    qCWarning(chunkedarq_js8)
        << "[QCALL] pending armed: askee=" << askee
        << "target=" << m.captured(QStringLiteral("target"))
        << "hops=" << hops
        << "windowMs=" << kQCallReplyWindowMs;
}

// [TODO #260, 2026-09-21] Remember that WE relayed something to a far
// end, so its relayed answer needs no ACK (see the header: #177's
// ruling, generalised off the executor). Reads the ADDRESSING only --
// one or more relay heads, then the far end -- never the payload.
//
//   "KJ4RMO> KG5RKW E? F!701C"   -> target KG5RKW  (head + far end)
//   "KJ4RMO>KG5RKW> anything"    -> target KG5RKW  (heads only form)
//   "KG5RKW SNR?"                -> nothing: not relayed, no ACK path
//
// Group and @ALLCALL heads are refused: a broadcast is not an ask of
// one station, and the far end of one is not a callsign we can match.
void UI_Constructor::noteRelayedAsk(QString const &sentMsg) {
    QString msg = sentMsg.toUpper().simplified();
    static QRegularExpression const kSelfPrefixRe{
        QStringLiteral(R"(^[A-Z0-9/]+:\s*)")};
    if (auto const pm = kSelfPrefixRe.match(msg); pm.hasMatch())
        msg = msg.mid(pm.capturedLength()).trimmed();
    // At least one head ("CALL>"), then the far end: either a second
    // head or a bare callsign before the body.
    static QRegularExpression const kRelayedRe{QStringLiteral(
        R"(^(?<heads>(?:[A-Z0-9/]+>\s*)+)(?<tail>[A-Z0-9/]+)?)")};
    auto const m = kRelayedRe.match(msg);
    if (!m.hasMatch())
        return;
    QStringList heads = m.captured(QStringLiteral("heads"))
                            .simplified()
                            .split(QLatin1Char('>'), Qt::SkipEmptyParts);
    QString target = m.captured(QStringLiteral("tail")).trimmed();
    if (target.isEmpty() || !Radio::is_callsign(target)) {
        // "A>B>" form: the LAST head is the far end.
        if (heads.size() < 2)
            return;
        target = heads.last().trimmed();
    }
    target = target.trimmed();
    if (target.isEmpty() || target.startsWith(QLatin1Char('@')) ||
        !Radio::is_callsign(target))
        return;
    for (QString const &h : heads)
        if (h.trimmed().startsWith(QLatin1Char('@')))
            return;   // broadcast head: not an ask of one station
    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_relayedAsks.begin(); it != m_relayedAsks.end();) {
        if (now - it->askedMs > kRelayedAskWindowMs ||
            Radio::same_station(it->target, target))
            it = m_relayedAsks.erase(it);
        else
            ++it;
    }
    m_relayedAsks.append({target, now});
    qCWarning(chunkedarq_js8)
        << "[RELAYASK] noted: we relayed an ask to" << target
        << "-- its relayed answer will not be ACKed"
        << "pending=" << m_relayedAsks.size();
}

// [TODO #260] Does a relayed message from this ORIGINATOR answer an
// ask of ours? Consumes the record: one ask, one suppression, so a
// later unsolicited relay from the same station is ACKed normally.
bool UI_Constructor::relayedAskAnswered(QString const &originator) {
    if (originator.isEmpty())
        return false;
    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    bool hit = false;
    for (auto it = m_relayedAsks.begin(); it != m_relayedAsks.end();) {
        if (now - it->askedMs > kRelayedAskWindowMs) {
            it = m_relayedAsks.erase(it);
        } else if (!hit && Radio::same_station(it->target, originator)) {
            hit = true;
            it = m_relayedAsks.erase(it);
        } else {
            ++it;
        }
    }
    return hit;
}

// [#161 querycall] Bind a "YES +snr (age)" to the pending query and
// feed the hearing store with a BACKDATED third-party edge.
bool UI_Constructor::bindCallQueryReply(QString const &responder,
                                        QString const &replyText,
                                        int const dial) {
    static QRegularExpression const kYesSnrAgeRe{QStringLiteral(
        R"(^([+-]\d{1,3})\s*\((NOW|\d+[SMHD])\)$)")};
    auto const m = kYesSnrAgeRe.match(replyText.toUpper().simplified());
    if (!m.hasMatch())
        return false;
    QString const key = responder.toUpper();
    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    // [groupbind 2026-09-21] Newest first. A station we asked directly
    // answers ITS entry; anyone else is answering the newest GROUP
    // query, whatever the group is called. The old code looked up the
    // responder, then the literal "@ALLCALL", and for a #237 group
    // shout found neither.
    int idx = -1;
    for (int i = m_pendingCallQueries.size() - 1; i >= 0; --i)
        if (m_pendingCallQueries.at(i).askee == key) {
            idx = i;
            break;
        }
    bool const wildcard = (idx < 0);
    if (wildcard)
        for (int i = m_pendingCallQueries.size() - 1; i >= 0; --i)
            if (m_pendingCallQueries.at(i).askee.startsWith(
                    QLatin1Char('@'))) {
                idx = i;
                break;
            }
    if (idx < 0)
        return false;
    auto it = m_pendingCallQueries.begin() + idx;
    if (now - it->sentMs > kQCallReplyWindowMs) {
        m_pendingCallQueries.erase(it); // stale — never bind
        return false;
    }
    int const snr = m.captured(1).toInt();
    QString const age = m.captured(2);
    qint64 ageSecs = 0;
    if (age != QStringLiteral("NOW")) {
        qint64 const n = age.chopped(1).toLongLong();
        switch (age.back().toLatin1()) {
        case 'S': ageSecs = n; break;
        case 'M': ageSecs = n * 60; break;
        case 'H': ageSecs = n * 3600; break;
        case 'D': ageSecs = n * 86400; break;
        }
    }
    // Backdate: reported age + inbound transit (hops x 3 frames at
    // NORMAL speed) — the sighting predates the reply's arrival.
    qint64 const transitSecs =
        qint64{it->hops} * kQCallFramesPerHop * kQCallFrameSecs;
    QDateTime const when = DriftingDateTime::currentDateTimeUtc()
                               .addSecs(-(ageSecs + transitSecs));
    QString const target = it->target;
    if (!wildcard)
        m_pendingCallQueries.erase(it); // direct query: one answer
    if (m_spotMapWindow) {
        QString const band = m_config.bands()->find(
            static_cast<Radio::Frequency>(dial));
        m_spotMapWindow->addHearingReport(
            band, responder, QString{}, {target}, {QString{}},
            /*reportedToMeSnr=*/-99, when, snr);
    }
    qCWarning(chunkedarq_js8)
        << "[QCALL] bound: " << responder << "hears" << target
        << "snr=" << snr << "age=" << age
        << "backdatedSecs=" << (ageSecs + transitSecs);
    return true;
}

// [ARQ level 4] ONE authority for the form wire shape. Level >= 4:
// the sparse reply packet when there is one, else a trimmed copy of
// the form (same filename). Level 3: the complete document as-is —
// the graceful fallback a shipped build simply saves.
QString UI_Constructor::formWirePath(QString const &fullPath,
                                     QString const &sparsePath,
                                     int const level) const {
    if (level >= ChunkedArq::ARQ_LEVEL_ICS213) {
        if (!sparsePath.isEmpty() && QFile::exists(sparsePath))
            return sparsePath;
        return ICS213Dialog::writeTrimmedWireCopy(fullPath);
    }
    return fullPath;
}

void UI_Constructor::startFileTransferViaArq(QString const &filePath,
                                             QString const &peer,
                                             bool const requireLevel2,
                                             QString const &formSparsePath) {
    // [BUILD 339 TODO #103] Format auto-negotiation. Cache hit (any
    // level) → send immediately. Unknown peer → stash the transfer,
    // auto-send QUERY ARQ?, resume from the capability-capture hook
    // (processCommandActivity) or fall back to V1 on timeout.
    // [ICS213 v1gate] Form sends REQUIRE a "YES <2|3>" — a V1-cached
    // peer aborts here; YES 1 and silence abort at their capture
    // sites. (V3 is Subspace-only; the existing dispatch drops to V2
    // at other speeds — this gate is only about refusing V1.)
    QString const key = peer.toUpper();
    if (m_peerArqLevel.contains(key)) {
        int const level = m_peerArqLevel.value(key);
        if (requireLevel2 && level < 2) {
            notifyFormTransferAborted(
                peer,
                QStringLiteral("peer advertised V1 earlier this "
                               "session"));
            return;
        }
        startFileTransferWithFormat(
            requireLevel2 ? formWirePath(filePath, formSparsePath, level)
                          : filePath,
            peer, level);
        return;
    }
    beginCapabilityNegotiation(peer, filePath, QString(),
                               requireLevel2, formSparsePath);
    int const gen = ++m_capQueryGen;
    qCWarning(chunkedarq_js8)
        << "[FT-TX] peer capability unknown — auto-querying" << peer
        << "gen=" << gen;
    // Standard auto-reply enqueue path — NOT the ARQ direct-TX hook,
    // which rode leftover TX-button state and got killed by its
    // completion logic 120 ms after parking (observed 2026-07-17).
    enqueueMessage(PriorityHigh,
                   QStringLiteral("%1 QUERY ARQ?").arg(peer), -1,
                   nullptr);
    // [BUILD 352 capUnify] Reply window arms at TX-done, not here.
    armCapQueryTimeout(gen);
}

// [ICS213 v1gate] Modeless notice: the form transfer did NOT start.
// The form FILE is already saved (writeFormFile ran before the send),
// so the operator can hand it to a capable station via "Send file…" —
// deliberately no extra UI for that (operator decision 2026-08-18).
// [noreplyabort 2026-09-27, operator ruling + operator's wording] The
// ONE notice for "the peer never answered QUERY ARQ?". Shown by all
// three transfer kinds, because after this ruling all three abort on
// silence rather than one aborting and two degrading to V1.
//
// The causes are listed rather than guessed at because silence is
// genuinely ambiguous and we must not pretend otherwise: the query or
// the two-frame reply is easily stepped on, and from Build 493 a
// station with auto-reply off answers nothing at all by design.
void UI_Constructor::notifyNegotiationNoReply(QString const &peer,
                                              QString const &title,
                                              QString const &extra) {
    QString body = QStringLiteral(
        "%1 did not reply to the protocol negotiation message.\n\n"
        "Possible causes are:\n"
        "- Not receiving the message, or\n"
        "- Auto-reply is disabled, or\n"
        "- Obsolete version of Subspace, or using a legacy JS8 "
        "version.").arg(peer);
    if (!extra.isEmpty())
        body += QStringLiteral("\n\n") + extra;
    auto *box = new QMessageBox(this);
    box->setWindowTitle(title);
    box->setText(body);
    box->setIcon(QMessageBox::Warning);
    box->setStandardButtons(QMessageBox::Ok);
    box->setWindowModality(Qt::NonModal);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->show();
}

void UI_Constructor::notifyFormTransferAborted(QString const &peer,
                                               QString const &why) {
    auto *box = new QMessageBox(this);
    box->setWindowTitle(QStringLiteral("ICS-213 form not sent"));
    box->setText(
        QStringLiteral(
            "%1 did not confirm V2/V3 ARQ capability (%2).\n\n"
            "The form transfer was cancelled.\n"
            "The form file is saved in the ICS213 folder; "
            "you can still send it with \"Send file\u2026\".")
            .arg(peer, why));
    box->setIcon(QMessageBox::Warning);
    box->setStandardButtons(QMessageBox::Ok);
    box->setWindowModality(Qt::NonModal);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->show();
}

// [BUILD 340] Web-link send with the same capability negotiation as
// file transfers: cache hit level>=2 → native L/V1; level 1 → legacy
// link.txt file transfer (fielded builds decode that); unknown →
// park on the auto-query state machine (m_pendingLinkUrl).
void UI_Constructor::sendWebLink(QString const &url,
                                 QString const &peer) {
    QString const key = peer.toUpper();
    if (m_peerArqLevel.contains(key)) {
        int const level = m_peerArqLevel.value(key);
        if (level >= 2) {
            QString const body = FileTransfer::buildLinkBody(url);
            if (body.isEmpty()) {
                JS8MessageBox::warning_message(
                    this, QStringLiteral("Not a web link"),
                    QStringLiteral("Could not encode the link."));
                return;
            }
            qCWarning(chunkedarq_js8)
                << "[LT-TX] native link form for peer=" << peer
                << "(level=" << level << ")";
            dispatchArqBody(body, peer, level);
        } else {
            qCWarning(chunkedarq_js8)
                << "[LT-TX] legacy link.txt fallback for peer="
                << peer << "(level=" << level << ")";
            // [#288] this instance's temp dir, not the shared one
            QString const linkPath =
                m_config.temp_dir().absoluteFilePath(
                    QStringLiteral("link.txt"));
            QFile linkFile(linkPath);
            if (!linkFile.open(QIODevice::WriteOnly |
                               QIODevice::Truncate)) {
                JS8MessageBox::warning_message(
                    this, QStringLiteral("File error"),
                    QStringLiteral("Could not create %1.")
                        .arg(linkPath));
                return;
            }
            linkFile.write(url.toUtf8());
            linkFile.write("\n");
            linkFile.close();
            startFileTransferWithFormat(linkPath, peer, level);
        }
        return;
    }
    // Capability unknown — park the LINK on the query state machine.
    beginCapabilityNegotiation(peer, QString(), url);
    int const gen = ++m_capQueryGen;
    qCWarning(chunkedarq_js8)
        << "[LT-TX] peer capability unknown — auto-querying" << peer
        << "gen=" << gen;
    enqueueMessage(PriorityHigh,
                   QStringLiteral("%1 QUERY ARQ?").arg(peer), -1,
                   nullptr);
    // [BUILD 352 capUnify] Reply window arms at TX-done, not here.
    armCapQueryTimeout(gen);
}

// [BUILD 352 capUnify] Arm the QUERY ARQ? reply window at TX-done —
// see the declaration comment in mainwindow.h. The submode is sampled
// INSIDE the deferred callback (i.e., at the moment our query finished
// airing), mirroring armAckTimer's #121 acktrack behaviour, so a speed
// change between enqueue and TX-done sizes the window from the speed
// the query actually went out in. A stale fire (negotiation already
// resumed or aborted while we waited for TX-idle) is harmless: the
// armed timer lands in onCapQueryTimeout's generation guard.
void UI_Constructor::armCapQueryTimeout(int const gen) {
    QPointer<UI_Constructor> const self(this);
    auto const arm = [self, gen]() {
        if (!self) return;
        // [BUILD 353 bounddec] 2-frame YES → decide at B0+4P on the
        // period grid (Subspace keeps its ms budget internally).
        int const capMs = ChunkedArq::replyDeadlineMsForSubmode(
            self->m_nSubMode, ChunkedArq::CAP_QUERY_REPLY_FRAMES,
            DriftingDateTime::currentMSecsSinceEpoch(),
            static_cast<int>(self->m_TxDelay * 1000));
        qCWarning(chunkedarq_js8)
            << "[FT-TX] capability reply window armed post-TX-done:"
            << "gen=" << gen << "capMs=" << capMs;
        QTimer::singleShot(capMs, self, [self, gen]() {
            if (self) self->onCapQueryTimeout(gen);
        });
    };
    if (m_chunkedArq) {
        m_chunkedArq->runAfterTxIdle(arm);
    } else {
        // No manager (shouldn't happen on any negotiation path) —
        // degrade to the old enqueue-anchored arm rather than hanging
        // the negotiation with no timeout at all.
        arm();
    }
}

// [BUILD 339 TODO #103] Query-state timeout: one retry, then V1
// fallback. Guarded by generation — acts only on the attempt that
// armed it; no-op if that attempt already resumed or aborted.
void UI_Constructor::onCapQueryTimeout(int const gen) {
    if (gen != m_capQueryGen ||
        (m_pendingFilePath.isEmpty() && m_pendingLinkUrl.isEmpty()))
        return;
    if (m_capQueryRetries < 1) {
        ++m_capQueryRetries;
        // [BUILD 341 capTimeout] Bump the generation on retry so the
        // ORIGINAL window's timer (which may still be live — the
        // missing-digits YES capture can fire this path early) goes
        // stale instead of double-firing into a premature V1
        // fallback. The re-armed timer carries the new generation.
        int const newGen = ++m_capQueryGen;
        qCWarning(chunkedarq_js8)
            << "[FT-TX] capability query retry for"
            << m_pendingFilePeer << "gen=" << gen
            << "→" << newGen;
        enqueueMessage(PriorityHigh,
                       QStringLiteral("%1 QUERY ARQ?")
                           .arg(m_pendingFilePeer), -1,
                       nullptr);
        // [BUILD 352 capUnify] Reply window arms at TX-done, not here.
        armCapQueryTimeout(newGen);
        return;
    }
    bool const requiredV2 = m_pendingRequiresV2;
    QString path, link, pr;
    takeCapabilityNegotiation(&path, &link, &pr);
    // [noreplyabort 2026-09-27, operator ruling] TWO SILENCES = ABORT,
    // for EVERY transfer kind. This replaces the V1 fallback that file
    // and link transfers used to take here; the form path already
    // aborted and is now simply one of three.
    //
    // WHY THE FALLBACK WENT. Falling back to V1 treated silence as
    // "assume the weakest peer", and silence does not mean that. The
    // query or the two-frame reply is easily stepped on, and a fully
    // capable station can be unable to answer: from Build 493 one with
    // auto-reply off answers nothing by design, and any station
    // answers nothing during an auto-route run or with transmit
    // disabled. Degrading such a peer to V1 spends far more air than
    // the transfer needs, for a limitation it does not have.
    // Operator, 2026-09-27: "what i don't want to do is offer the
    // degraded performance for no-reply to QUERY ARQ ... they may have
    // the appropriate build for better performance, but can't reply."
    //
    // MEASURED: the last peer that ever answered "YES 1" to this
    // station did so on 2026-08-10, seven weeks before this change. Of
    // 43 capability replies logged since 2026-09-01, none was level 1
    // (six level 2, ten level 3, twenty-seven level 4). The population
    // the fallback existed to serve is not on the air.
    //
    // NOT a retry point: armCapQueryTimeout has already spent its one
    // retry before reaching here, so a single stepped-on reply never
    // lands in this branch.
    //
    // An affirmative "YES 1" is UNTOUCHED and still sends V1. That is
    // the peer stating its capability, not silence, and it is handled
    // at the capture site with its own wording.
    //
    // Silence is still never cached, so the next attempt re-queries
    // and a peer that was merely stepped on succeeds then.
    QString title = QStringLiteral("File not sent");
    QString extra;
    if (requiredV2) {
        title = QStringLiteral("ICS-213 form not sent");
        // [noreplyabort] The old wording here said the form "can still
        // be sent with Send file...". After this ruling that path
        // negotiates too and would stop the same way, so the sentence
        // would have sent the operator round a loop.
        extra = QStringLiteral(
            "The form file is saved in the ICS213 folder and can be "
            "sent later.");
    } else if (!link.isEmpty()) {
        title = QStringLiteral("Web link not sent");
    }
    qCWarning(chunkedarq_js8)
        << "[FT-TX] transfer aborted — no capability reply from" << pr
        << "kind=" << (requiredV2 ? "form"
                                  : (link.isEmpty() ? "file" : "link"))
        << "(not cached; silence may be QRM)";
    notifyNegotiationNoReply(pr, title, extra);
}

void UI_Constructor::startFileTransferWithFormat(
    QString const &filePath, QString const &peer, int const peerLevel) {
    // [2026-07-23] Report the PROVENANCE of peerLevel. These logs used
    // to print "(cached level=N)" unconditionally, which was a lie on
    // the timeout path: a peer that never answered QUERY ARQ? is NOT
    // cached (silence is never cached — see processCommandActivity),
    // it is merely being sent as V1 for THIS transfer. That produced
    // contradictory log pairs ("no capability reply … not cached"
    // immediately followed by "cached level=1") and made it look like
    // silence was poisoning the cache. Derive the truth from the cache
    // itself so the two can never disagree again.
    QString const levelSrc =
        (m_peerArqLevel.value(peer.toUpper(), -1) == peerLevel)
            ? QStringLiteral("cached from YES reply")
            : QStringLiteral("assumed for this transfer only — no "
                             "reply to QUERY ARQ?, NOT cached");
    QFileInfo const fi(filePath);
    if (!fi.exists() || !fi.isReadable()) {
        JS8MessageBox::warning_message(
            this, QStringLiteral("File error"),
            QStringLiteral("Cannot read file:\n%1").arg(filePath));
        return;
    }
    if (fi.size() > FileTransfer::MAX_FILE_BYTES) {
        JS8MessageBox::warning_message(
            this, QStringLiteral("File too large"),
            QStringLiteral(
                "File is %1 KB — too large to send over radio. Even "
                "with the built-in compression, transfers max out at "
                "a few KB on the air.")
                .arg(fi.size() / 1024));
        return;
    }

    FileTransfer::FileHeader header;

    // [TODO #107] V3 native-binary arm: requires BOTH peer level >= 3
    // AND Subspace mode (raw frames exist only in the Subspace
    // transport) — otherwise SILENT V2/V1 fallback (operator decision
    // 2026-07-18). Qualification: envelope must fit 99 chunks at the
    // default chunk size.
    if (peerLevel >= 3 && m_nSubMode == Varicode::JS8CallFT2) {
        QByteArray const envelope =
            FileTransfer::buildSendBodyV3(filePath, header);
        if (!envelope.isEmpty()) {
            int const needed = NativeBinary::chunksNeeded(
                envelope.size(), NativeBinary::DEFAULT_CHUNK_BYTES);
            if (needed > ChunkedArq::MAX_CHUNKS_ROLLOVER) {
                JS8MessageBox::warning_message(
                    this, QStringLiteral("File too large"),
                    QStringLiteral(
                        "After compression this file needs %1 bytes "
                        "on the air; the Subspace maximum is %2 "
                        "bytes. Send a smaller file.")
                        .arg(envelope.size())
                        .arg(ChunkedArq::MAX_CHUNKS_ROLLOVER *
                             NativeBinary::DEFAULT_CHUNK_BYTES));
                return;
            }
            qCWarning(chunkedarq_js8)
                << "[FT-TX] wire format V3 NATIVE for peer=" << peer
                << "(level=" << peerLevel << "," << levelSrc
                << ") envelopeBytes=" << envelope.size()
                << "chunks=" << needed;
            dispatchArqBodyBinary(envelope, peer);
            return;
        }
        qCWarning(chunkedarq_js8)
            << "[FT-TX] V3 envelope build failed — falling back to V2";
    } else if (peerLevel >= 3) {
        qCWarning(chunkedarq_js8)
            << "[FT-TX] peer is level 3 but mode is not Subspace — "
               "silent V2 fallback";
    }

    // [BUILD 339 TODO #103] Wire-format negotiation: V2 (single-
    // envelope binary header, ~2 sub-messages smaller) only for
    // peers that advertised ARQ protocol level >= 2 via QUERY ARQ?
    // this session; V1 for everyone else (including never-queried
    // peers — V1 is always safe).
    QString const body =
        (peerLevel >= 2) ? FileTransfer::buildSendBodyV2(filePath, header)
                         : FileTransfer::buildSendBody(filePath, header);
    qCWarning(chunkedarq_js8)
        << "[FT-TX] wire format" << (peerLevel >= 2 ? "V2" : "V1")
        << "for peer=" << peer << "(level=" << peerLevel << ","
        << levelSrc << ")";
    // [BUILD 339 TODO #104] Stage-2 qualification: chunk count is a
    // property of the BUILT body (format-dependent — a file can
    // overflow as V1 but fit as V2), and the ceiling is a property
    // of the PEER (31 below level 3, 99 with rollover). Bail here,
    // before any air time, with a message naming the real constraint.
    if (!body.isEmpty()) {
        int const needed = ChunkedArq::splitIntoChunks(body).size();
        int const maxChunks = (peerLevel >= 2)
                                  ? ChunkedArq::MAX_CHUNKS_ROLLOVER
                                  : ChunkedArq::MAX_CHUNKS_PER_MESSAGE;
        if (needed > maxChunks) {
            qCWarning(chunkedarq_js8)
                << "[FT-TX] disqualified: needs" << needed
                << "sub-messages; peer max" << maxChunks
                << "(level" << peerLevel << ")";
            if (peerLevel < 2 &&
                needed <= ChunkedArq::MAX_CHUNKS_ROLLOVER) {
                JS8MessageBox::warning_message(
                    this, QStringLiteral("File too large for peer"),
                    QStringLiteral(
                        "This file needs %1 sub-messages; %2's build "
                        "supports %3 (about 1 KB). They need a newer "
                        "build — or send a smaller file.")
                        .arg(needed).arg(peer).arg(maxChunks));
            } else {
                // [BUILD 342.21 sizeMsg] Current-situation maximum,
                // plus the ONE actionable suggestion: when both
                // stations speak Subspace but we're in a legacy
                // speed, switching modes genuinely raises the
                // ceiling (V3 native ~6 KB vs V2 text ~3.7 KB).
                QString body = QStringLiteral(
                    "This file needs %1 sub-messages; the maximum "
                    "here is %2. Send a smaller file.")
                                   .arg(needed)
                                   .arg(ChunkedArq::MAX_CHUNKS_ROLLOVER);
                if (peerLevel >= 3 &&
                    m_nSubMode != Varicode::JS8CallFT2) {
                    body += QStringLiteral(
                        "\n\nTip: both stations support Subspace — "
                        "switch your Speed to Subspace to send "
                        "larger files (up to about 6 KB on the "
                        "air).");
                }
                JS8MessageBox::warning_message(
                    this, QStringLiteral("File too large"), body);
            }
            return;
        }
    }
    if (body.isEmpty()) {
        JS8MessageBox::warning_message(
            this, QStringLiteral("File transfer failed"),
            QStringLiteral("Could not build send body for %1 "
                           "(see log for detail).").arg(filePath));
        return;
    }

    qCWarning(chunkedarq_js8)
        << "[FT-TX] dispatching to ChunkedArq — peer=" << peer
        << "name=" << header.name
        << "bytes=" << header.bytes
        << "wireBodyChars=" << body.size();
    dispatchArqBody(body, peer, peerLevel);
}

// [BUILD 340] Shared ARQ dispatch tail for file AND web-link sends:
// auto-enable ARQ (restored on sendComplete/sendFailed via msgId
// bookkeeping), peer-level-aware chunk cap, immediate restore when
// sendChunked rejects at pre-flight.
void UI_Constructor::dispatchArqBody(QString const &body,
                                     QString const &peer,
                                     int const peerLevel) {
    // [FILE-XFER build 282] Capture ARQ state and auto-enable it for
    // this transfer. We restore the prior state when the matching
    // sendComplete / sendFailed fires (gated on msgId so concurrent
    // ARQ traffic for other peers doesn't trip the restore).
    bool const arqWasOn = ui->actionModeReplicatorProtocol &&
                          ui->actionModeReplicatorProtocol->isChecked();
    bool arqAutoEnabled = false;
    if (!arqWasOn && ui->actionModeReplicatorProtocol) {
        ui->actionModeReplicatorProtocol->setChecked(true);
        arqAutoEnabled = true;
        qCWarning(chunkedarq_js8)
            << "[FT-TX] ARQ auto-enabled for file transfer; will "
               "restore to OFF on sendComplete/sendFailed";
    }

    int const sendMaxChunks = (peerLevel >= 2)
                                  ? ChunkedArq::MAX_CHUNKS_ROLLOVER
                                  : ChunkedArq::MAX_CHUNKS_PER_MESSAGE;
    auto const res =
        m_chunkedArq->sendChunked(peer, body, m_nSubMode, sendMaxChunks);
    if (res.ok) {
        if (arqAutoEnabled) {
            m_fileSendMsgId           = res.msgId;
            m_arqStateBeforeFileSend  = arqWasOn;
        }
    } else if (arqAutoEnabled) {
        // sendChunked rejected at pre-flight (too_long, busy, etc.).
        // No async sendComplete / sendFailed will fire on our auto-
        // enable, so restore ARQ immediately.
        ui->actionModeReplicatorProtocol->setChecked(arqWasOn);
        qCWarning(chunkedarq_js8)
            << "[FT-TX] sendChunked rejected (" << res.error
            << "); ARQ restored to prior state immediately";
    }
}

// [TODO #107] Binary sibling of dispatchArqBody: same ARQ auto-enable
// + msgId-gated restore bookkeeping, dispatching the raw envelope via
// sendChunkedBinary. [K-FALLBACK 2026-07-21] chunkBytes parameterized
// (K=8 default; the fail-dialog retry re-enters here at K=4), and the
// envelope is retained for that offer — the V3 mirror of the V2 text
// path restoring the failed body into the outgoing box for a retry.
void UI_Constructor::dispatchArqBodyBinary(QByteArray const &envelope,
                                           QString const &peer,
                                           int const chunkBytes) {
    bool const arqWasOn = ui->actionModeReplicatorProtocol &&
                          ui->actionModeReplicatorProtocol->isChecked();
    bool arqAutoEnabled = false;
    if (!arqWasOn && ui->actionModeReplicatorProtocol) {
        ui->actionModeReplicatorProtocol->setChecked(true);
        arqAutoEnabled = true;
        qCWarning(chunkedarq_js8)
            << "[V3-TX] ARQ auto-enabled for native transfer; will "
               "restore on sendComplete/sendFailed";
    }
    auto const res = m_chunkedArq->sendChunkedBinary(
        peer, envelope, m_nSubMode, chunkBytes);
    if (res.ok) {
        m_v3SendEnvelope   = envelope;
        m_v3SendPeer       = peer;
        m_v3SendMsgId      = res.msgId;
        m_v3SendChunkBytes = chunkBytes;
        if (arqAutoEnabled) {
            m_fileSendMsgId          = res.msgId;
            m_arqStateBeforeFileSend = arqWasOn;
        }
    } else if (arqAutoEnabled) {
        ui->actionModeReplicatorProtocol->setChecked(arqWasOn);
        qCWarning(chunkedarq_js8)
            << "[V3-TX] sendChunkedBinary rejected (" << res.error
            << "); ARQ restored immediately";
    }
}

void UI_Constructor::setShowColumn(QString tableKey, QString columnKey,
                                   bool value) {
    m_showColumnsCache[tableKey + columnKey] = QVariant(value);
    displayBandActivity();
    displayCallActivity();
}

bool UI_Constructor::showColumn(QString tableKey, QString columnKey,
                                bool default_) {
    return m_showColumnsCache.value(tableKey + columnKey, QVariant(default_))
        .toBool();
}

QString UI_Constructor::columnLabel(QString defaultLabel) {
    bool minimalLabels = showColumn("all", "minimal_labels", false);

    // If we are not rendering minimal labels, return the default
    if (!minimalLabels) {
        return defaultLabel;
    }

    // If there is an entry, send it, if not, return default
    return m_columnLabelMap.value(defaultLabel, defaultLabel);
}

void UI_Constructor::buildShowColumnsMenu(QMenu *menu, QString tableKey) {
    QList<QPair<QString, QString>> columnKeys = {
        {"Frequency Offset", "offset"},
        {"Last heard timestamp", "timestamp"},
        {"SNR", "snr"},
        {"Time Delta", "tdrift"},
        {"Mode Speed", "submode"},
    };

    QMap<QString, bool> defaultOverride = {
        {"submode", false},  {"tdrift", false},  {"grid", false},
        {"distance", false}, {"azimuth", false}, {"minimal_labels", false}};

    // [bandcall3] The band table's Callsign column exists only in
    // callsign list mode; its hide toggle appears (before Frequency
    // Offset) only there.
    if (tableKey == "band" && bandListByCall()) {
        columnKeys.prepend({"Callsign", "callsign"});
    }

    if (tableKey == "call") {
        columnKeys.prepend({"Callsign", "callsign"});
        columnKeys.append({
            {"Grid Locator", "grid"},
            {"Distance", "distance"},
            {"Azimuth", "azimuth"},
            {"Worked Before", "log"},
            {"Logged Name", "logName"},
            {"Logged Comment", "logComment"},
        });
    }

    columnKeys.prepend({"Minimal Column Labels", "minimal_labels"});
    columnKeys.prepend({"Show Column Labels", "labels"});

    int columnIndex = 0;
    QString origTableKey = tableKey;
    foreach (auto p, columnKeys) {
        auto columnLabel = p.first;
        auto columnKey = p.second;

        auto a = menu->addAction(columnLabel);
        a->setCheckable(true);

        // Add separator after second item
        // If this is the second item, it is the minimal labels item, so set the
        // table key to all
        if (++columnIndex == 2) {
            tableKey = "all";
            menu->addSeparator();
        }

        bool showByDefault = true;
        if (defaultOverride.contains(columnKey)) {
            showByDefault = defaultOverride[columnKey];
        }
        a->setChecked(showColumn(tableKey, columnKey, showByDefault));

        connect(a, &QAction::triggered, this, [this, a, tableKey, columnKey]() {
            setShowColumn(tableKey, columnKey, a->isChecked());
        });

        // If we have switched to a custom table key in this iteration, reset to
        // the original key
        if (tableKey != origTableKey) {
            tableKey = origTableKey;
        }
    }
}

void UI_Constructor::setSortBy(QString key, QString value) {
    m_sortCache[key] = QVariant(value);
    displayBandActivity();
    displayCallActivity();
}

QString UI_Constructor::getSortBy(QString const &key,
                                  QString const &defaultValue) const {
    return m_sortCache.value(key, QVariant(defaultValue)).toString();
}

UI_Constructor::SortByReverse
UI_Constructor::getSortByReverse(QString const &key,
                                 QString const &defaultValue) const {
    auto const sortBy = getSortBy(key, defaultValue);
    auto const reverse = sortBy.startsWith("-");

    return {reverse ? sortBy.sliced(1) : sortBy, reverse};
}

void UI_Constructor::buildSortByMenu(QMenu *menu, QString key,
                                     QString defaultValue,
                                     QList<QPair<QString, QString>> values) {
    auto currentSortBy = getSortBy(key, defaultValue);

    QActionGroup *g = new QActionGroup(menu);
    g->setExclusive(true);

    foreach (auto p, values) {
        auto k = p.first;
        auto v = p.second;
        auto a = menu->addAction(k);
        a->setCheckable(true);
        a->setChecked(v == currentSortBy);
        a->setActionGroup(g);

        connect(a, &QAction::triggered, this, [this, a, key, v]() {
            if (a->isChecked()) {
                setSortBy(key, v);
            }
        });
    }
}

void UI_Constructor::buildBandActivitySortByMenu(QMenu *menu) {
    QList<QPair<QString, QString>> values =
                    {{"Frequency offset", "offset"},
                     {"Last heard timestamp (oldest first)", "timestamp"},
                     {"Last heard timestamp (recent first)", "-timestamp"},
                     {"SNR (weakest first)", "snr"},
                     {"SNR (strongest first)", "-snr"},
                     {"Mode Speed (slowest first)", "submode"},
                     {"Mode Speed (fastest first)", "-submode"}};
    // [bandcall] The Callsign sort exists only while the table lists
    // by callsign (operator ruling). If "call" is the stored sort and
    // the operator switches back to offset listing, the renderer falls
    // back to the offset baseline (no comparator matches "call").
    if (bandListByCall())
        values.append(qMakePair(QString("Callsign"), QString("call")));
    buildSortByMenu(menu, "bandActivity", "offset", values);
}

// [bandcall] "List by..." submenu for the band activity table:
// Offset (classic, one row per offset) or Callsign (one row per
// station). Persisted as Common/ListBy.
bool UI_Constructor::bandListByCall() const {
    return m_bandListBy == QLatin1String("call");
}

void UI_Constructor::setBandListBy(QString const &value) {
    m_bandListBy = value;
    displayBandActivity();
}

void UI_Constructor::buildBandActivityListByMenu(QMenu *menu) {
    QActionGroup *g = new QActionGroup(menu);
    g->setExclusive(true);

    for (auto const &p :
         {QPair<QString, QString>{"Offset", "offset"},
          QPair<QString, QString>{"Callsign", "call"}}) {
        auto v = p.second;
        auto a = menu->addAction(p.first);
        a->setCheckable(true);
        a->setChecked(v == m_bandListBy);
        a->setActionGroup(g);
        connect(a, &QAction::triggered, this, [this, a, v]() {
            if (a->isChecked()) {
                setBandListBy(v);
            }
        });
    }
}

void UI_Constructor::buildCallActivitySortByMenu(QMenu *menu) {
    buildSortByMenu(menu, "callActivity", "callsign",
                    {{"Callsign", "callsign"},
                     {"Callsigns Replied (recent first)", "ackTimestamp"},
                     {"Frequency offset", "offset"},
                     {"Distance (closest first)", "distance"},
                     {"Distance (farthest first)", "-distance"},
                     {"Azimuth", "azimuth"},
                     {"Last heard timestamp (oldest first)", "timestamp"},
                     {"Last heard timestamp (recent first)", "-timestamp"},
                     {"SNR (weakest first)", "snr"},
                     {"SNR (strongest first)", "-snr"},
                     {"Mode Speed (slowest first)", "submode"},
                     {"Mode Speed (fastest first)", "-submode"}});
}

void buildQueryMenu(); // JS8_Mainwindow/buildQueryMenu.cpp

void UI_Constructor::buildRelayMenu(QMenu *menu) {
    auto now = DriftingDateTime::currentDateTimeUtc();
    int callsignAging = m_config.callsign_aging();
    foreach (auto cd, m_callActivity.values()) {
        if (callsignAging &&
            cd.utcTimestamp.secsTo(now) / 60 >= callsignAging) {
            continue;
        }

        menu->addAction(buildRelayAction(cd.call));
    }
}

QAction *UI_Constructor::buildRelayAction(QString call) {
    QAction *a = new QAction(call, nullptr);
    connect(a, &QAction::triggered, this,
            [this, call]() { prependMessageText(QString("%1>").arg(call)); });
    return a;
}

void UI_Constructor::buildEditMenu(QMenu *menu, QTextEdit *edit) {
    bool hasSelection = !edit->textCursor().selectedText().isEmpty();

    auto cut = menu->addAction("Cu&t");
    cut->setEnabled(hasSelection && !edit->isReadOnly());
    connect(edit, &QTextEdit::copyAvailable, this,
            [edit, cut](bool copyAvailable) {
                cut->setEnabled(copyAvailable && !edit->isReadOnly());
            });
    connect(cut, &QAction::triggered, this, [edit]() {
        edit->copy();
        edit->textCursor().removeSelectedText();
    });

    auto copy = menu->addAction("&Copy");
    copy->setEnabled(hasSelection);
    connect(edit, &QTextEdit::copyAvailable, this,
            [copy](bool copyAvailable) { copy->setEnabled(copyAvailable); });
    connect(copy, &QAction::triggered, edit, &QTextEdit::copy);

    auto paste = menu->addAction("&Paste");
    paste->setEnabled(edit->canPaste());
    connect(paste, &QAction::triggered, edit, &QTextEdit::paste);
}

QMap<QString, QString> UI_Constructor::buildMacroValues() {
    auto lastActive =
        DriftingDateTime::currentDateTimeUtc().addSecs(-m_idleMinutes * 60);
    QString myIdle = since(lastActive).toUpper().replace("NOW", "0M");
    QString myVersion = version().replace("-devel", "").replace("-rc", "");

    QMap<QString, QString> values = {
        {"<MYCALL>", m_config.my_callsign()},
        {"<MYGRID4>", m_config.my_grid().left(4)},
        {"<MYGRID12>", m_config.my_grid().left(12)},
        {"<MYINFO>", m_config.my_info()},
        {"<MYHB>", m_config.hb_message()},
        {"<MYCQ>", m_config.cq_message()},
        {"<MYREPLY>", m_config.reply_message()},
        {"<MYSTATUS>", m_config.my_status()},

        {"<MYVERSION>", myVersion},
        {"<MYIDLE>", myIdle},
    };

    // [audit T5, operator 2026-10-14] The list shown is the authority:
    // in JTTY mode the JTTY call list, whose SNR is the station's own
    // (written by jttyNoteStation from its attributed message), never
    // the newest line that merely mentions the call. No <TDELTA> for a
    // JTTY station: its drift is always zero.
    auto selectedCall = callsignSelected();
    auto const &shown = shownCallActivity();
    if (shown.contains(selectedCall)) {
        auto cd = shown[selectedCall];

        values["<CALL>"] = selectedCall;
        if (!jttyMode())
            values["<TDELTA>"] = QString("%1 ms").arg((int)(1000 * cd.tdrift));

        if (cd.snr > -31) {
            values["<SNR>"] = Varicode::formatSNR(cd.snr);
        }
    }
#ifdef JS8_ENABLE_JTTY
    // A JTTY station selected but not in the list (its messages may all
    // be partial -- "expired" -- which the list does not take): the
    // selection fills <CALL>.
    // [operator 2026-10-25] In JS8 mode too, for a station heard only in
    // JTTY (a JTTY row selected on a JS8+JTTY frequency): the same
    // fallback as the SNR button.
    else if (!selectedCall.isEmpty()) {
        int unused = 0;
        if (jttyMode() || jttyStationSnr(selectedCall, &unused))
            values["<CALL>"] = selectedCall;
    }
    // In JTTY mode <SNR> is the station's own signal from its newest
    // credited message, complete or partial (jttyStationSnr). In JS8 mode
    // it is the fallback when the JS8 list has no reading.
    if (!selectedCall.isEmpty() &&
        (jttyMode() || !values.contains(QStringLiteral("<SNR>")))) {
        int snr = 0;
        if (jttyStationSnr(selectedCall, &snr))
            values["<SNR>"] = Varicode::formatSNR(snr);
    }
#endif

    // these macros can have recursive macros
    values["<MYINFO>"] = replaceMacros(values["<MYINFO>"], values, false);
    values["<MYSTATUS>"] = replaceMacros(values["<MYSTATUS>"], values, false);
    values["<MYCQ>"] = replaceMacros(values["<MYCQ>"], values, false);
    values["<MYHB>"] = replaceMacros(values["<MYHB>"], values, false);
    values["<MYREPLY>"] = replaceMacros(values["<MYREPLY>"], values, false);

    return values;
}

void UI_Constructor::buildColumnLabelMap() {
    // This is the map of full-length strings to shortened versions
    // Add new minimal labels here as needed
    m_columnLabelMap = {{"Callsigns", "Call"}, {"Callsigns (%1)", "Call(%1)"},
                        {"Callsign", "Call"},
                        {"Offset", "Off"},     {"SNR", "SN"},
                        {"Time Delta", "TD"},  {"Speed", "Sp"},
                        {"Distance", "Dist"},  {"Azimuth", "Az"},
                        {"%1 ms", "%1"},       {"%1 dB", "%1"},
                        {"%1 Hz", "%1"}};

    // Populate original header maps
    int cols = ui->tableWidgetRXAll->columnCount();
    for (int c = 0; c < cols; ++c) {
        QString label = ui->tableWidgetRXAll->horizontalHeaderItem(c)->text();

        m_origRxHeaderLabelMap[c] = label;
    }

    cols = ui->tableWidgetCalls->columnCount();
    for (int c = 0; c < cols; ++c) {
        QString label = ui->tableWidgetCalls->horizontalHeaderItem(c)->text();

        m_origCallActivityHeaderLabelMap[c] = label;
    }
}

void UI_Constructor::buildSuggestionsMenu(QMenu *menu, QTextEdit *edit,
                                          const QPoint &point) {
    if (!m_config.spellcheck()) {
        return;
    }

    bool found = false;

    auto c = edit->cursorForPosition(point);
    if (c.charFormat().underlineStyle() != QTextCharFormat::WaveUnderline) {
        return;
    }

    c.movePosition(QTextCursor::StartOfWord);
    c.movePosition(QTextCursor::EndOfWord, QTextCursor::KeepAnchor);

    auto word = c.selectedText().toUpper().trimmed();
    if (word.isEmpty()) {
        return;
    }

    QStringList suggestions = JSCChecker::suggestions(word, 5, &found);
    if (suggestions.isEmpty() && !found) {
        return;
    }

    if (suggestions.isEmpty()) {
        auto a = menu->addAction("No Suggestions");
        a->setDisabled(true);
    } else {
        foreach (auto suggestion, suggestions) {
            auto a = menu->addAction(suggestion);

            connect(a, &QAction::triggered, this, [edit, point, suggestion]() {
                auto c = edit->cursorForPosition(point);
                c.select(QTextCursor::WordUnderCursor);
                c.insertText(suggestion);
            });
        }
    }

    menu->addSeparator();
}

void UI_Constructor::buildSavedMessagesMenu(QMenu *menu) {
    auto values = buildMacroValues();

    foreach (QString macro, m_config.macros()->stringList()) {
        QAction *action = menu->addAction(replaceMacros(macro, values, false));
        connect(action, &QAction::triggered, this, [this, macro]() {
            auto values = buildMacroValues();
#ifdef JS8_ENABLE_JTTY
            // [TODO #300, operator 2026-10-14] During a JTTY send the entry
            // is TYPE-AHEAD: appended after everything in the box (never
            // over a highlight or into the text already on the air), and
            // picked up before the next piece like typed text.
            if (jttyMode() && isMessageQueuedForTransmit()) {
                auto *edit = ui->extFreeTextMsgEdit;
                if (edit->isReadOnly()) return; // type-ahead locked
                QString const add = replaceMacros(macro, values, true);
                QTextCursor c = edit->textCursor();
                c.clearSelection();
                c.movePosition(QTextCursor::End);
                QString const box = edit->toPlainText();
                if (!box.isEmpty() && !box.back().isSpace())
                    c.insertText(QStringLiteral(" "));
                c.insertText(add);
                edit->setTextCursor(c);
                edit->setFocus();
                return;
            }
#endif
            addMessageText(replaceMacros(macro, values, true));
            // [2026-07-14 operator request] No auto-send on saved-
            // message selection (previously fired toggleTx(true) when
            // transmit_directed() was set): the operator needs the
            // chance to choose plain Send vs "Send using ARQ" from
            // the chevron. The box is populated and focused; sending
            // is always an explicit second click now.
            ui->extFreeTextMsgEdit->setFocus();
        });
    }

    menu->addSeparator();

    auto editAction = new QAction(QString("&Edit Saved Messages"), menu);
    menu->addAction(editAction);
    connect(editAction, &QAction::triggered, this,
            [this]() { openSettings(5); });

    auto saveAction = new QAction(QString("&Save Current Message"), menu);
    saveAction->setDisabled(ui->extFreeTextMsgEdit->toPlainText().isEmpty());
    menu->addAction(saveAction);
    connect(saveAction, &QAction::triggered, this, [this]() {
        auto macros = m_config.macros();
        if (macros->insertRow(macros->rowCount())) {
            auto index = macros->index(macros->rowCount() - 1);
            macros->setData(index, ui->extFreeTextMsgEdit->toPlainText());
            writeSettings();
        }
    });
}

#ifdef JS8_ENABLE_JTTY
// [TODO #301] ONE test for "the box already starts with the address
// <CALL> <MYCALL>", used by the Directed-to button and the macro buttons
// (jttyPlaceMacro): whole words, so "K1JT WM8QX ..." is not "K1JT WM8Q".
static bool jttyStartsWithAddress(QString const &box, QString const &address) {
    if (address.isEmpty()) return false;
    QString const text = box.simplified();
    return text.compare(address, Qt::CaseInsensitive) == 0 ||
           text.startsWith(address + QLatin1Char(' '), Qt::CaseInsensitive);
}

// [TODO #314] The address of `call` placed at the front of the box (what
// the one-shot button did: an empty box gets it, typed text keeps its
// place behind it), and taken out again. Nothing while a send is queued.
void UI_Constructor::jttyLatchPutAddress(QString const &call) {
    if (call.isEmpty() || isMessageQueuedForTransmit()) return;
    // "<CALL> <MYCALL> ": the FT8-world "to from" form WSJT-X's own
    // spot rule reads (second word = sender); "<CALL> DE <MYCALL>"
    // is never spotted by it (JttyReceiveResultController.cpp).
    QString const address = QStringLiteral("%1 %2").arg(call, m_config.my_callsign());
    QString const current = ui->extFreeTextMsgEdit->toPlainText().simplified();
    if (current.isEmpty()) {
        addMessageText(address + QLatin1Char(' '), true);
        return;
    }
    // [TODO #301, operator 2026-10-14] Text already typed keeps its
    // place: the address is PREPENDED unless the text already starts
    // with it. The highlight is cleared first -- a highlighted
    // selection is what the next keystroke or insert replaces.
    if (jttyStartsWithAddress(current, address)) return;
    QTextCursor c = ui->extFreeTextMsgEdit->textCursor();
    c.clearSelection();
    ui->extFreeTextMsgEdit->setTextCursor(c);
    QTextCursor head(ui->extFreeTextMsgEdit->document());
    head.movePosition(QTextCursor::Start);
    head.insertText(address + QLatin1Char(' '));
    ui->extFreeTextMsgEdit->setFocus();
}

void UI_Constructor::jttyLatchTakeAddress(QString const &call) {
    if (call.isEmpty() || isMessageQueuedForTransmit()) return;
    QString const address = QStringLiteral("%1 %2").arg(call, m_config.my_callsign());
    QString const box = ui->extFreeTextMsgEdit->toPlainText();
    int lead = 0;
    while (lead < box.size() && box.at(lead).isSpace()) ++lead;
    if (!box.mid(lead).startsWith(address, Qt::CaseInsensitive)) return;
    int end = lead + address.size();
    if (end < box.size() && !box.at(end).isSpace()) return; // "K1JT WM8QX"
    while (end < box.size() && box.at(end) == QLatin1Char(' ')) ++end;
    // the rest of the box is left exactly as it was
    QTextCursor c(ui->extFreeTextMsgEdit->document());
    c.setPosition(0);
    c.setPosition(end, QTextCursor::KeepAnchor);
    c.removeSelectedText();
}

// [TODO #314, operator 2026-10-21] Latching puts the address in the box;
// unlatching, by any cause, takes it out.
void UI_Constructor::jttyDirectedLatchToggled(bool on) {
    m_jttyLatchRefill = false;
    if (!on) {
        QString const call = m_jttyLatchCall;
        m_jttyLatchCall.clear();
        jttyLatchTakeAddress(call);
        return;
    }
    QString const selectedCall = callsignSelected();
    if (!jttyMode() || selectedCall.isEmpty()) {
        ui->queryButton->setChecked(false);
        return;
    }
    m_jttyLatchCall = selectedCall;
    m_jttyLatchDial = operatingDial();
    jttyLatchPutAddress(selectedCall);
    // [TODO #322, operator 2026-10-27] a latch set and then left alone
    // clears on the same timer (the address blocks auto-replies).
    // [TODO #331] the address written into the box is a change, so the
    // countdown starts from textChanged; no separate arm.
}

// [operator 2026-10-21] The first-run band-activity hint, JTTY mode: once
// the first line with a callsign is on screen, a balloon points at it.
// Shown once (HintJttyBandLineShown); until then it waits, armed, for the
// mode and a line -- nothing else is skipped or consumed meanwhile.
// [operator 2026-10-27] The hint's flag exists only since build 508, so a
// station upgrading from an earlier build looked like a first-time JTTY
// user. Its own JTTY.TXT says otherwise.
bool UI_Constructor::jttyHistoryExists() const {
    return QFile::exists(
        m_config.writeable_data_dir().absoluteFilePath(QStringLiteral("JTTY.TXT")));
}

void UI_Constructor::showBandLineHint() {
    if (!jttyMode() || !isVisible() || QApplication::activeModalWidget()) return;
    auto *table = ui->tableWidgetRXAll;
    for (int row = 0; row < table->rowCount(); ++row) {
        auto *ci = table->item(row, BACallsign);
        if (!ci || ci->data(Qt::UserRole).toString().isEmpty()) continue;
        // pointed at the line's text (the callsign column may be hidden)
        auto *mi = table->item(row, BAMessage);
        QRect const rect = table->visualItemRect(mi ? mi : ci);
        if (!table->viewport()->rect().intersects(rect)) continue; // scrolled away
        m_bandLineHintArmed = false;
        m_settings->setValue("HintJttyBandLineShown", true);
        auto *balloon = new SpeechBalloon(
            tr("Click here to select this call sign.\n\n"
               "Double-click to QSY to their offset.\n\n"
               "Click on 'Directed to' button to use automatic 'to-from' "
               "addressing.\n\n"
               "Click here to dismiss."),
            table->viewport());
        balloon->setTargetRectOverride(rect);
        balloon->setTailSide(SpeechBalloon::TailSide::Top);
        balloon->showAtTarget();
        return;
    }
}

// [TODO #314] Kept current from updateButtonDisplay (every selection
// change, every second). Unlatched outside JTTY mode and off the dial it
// was latched on (mode and frequency changes). A deselect keeps the latch
// (the button is disabled meanwhile) and takes the address out; a new
// selection puts its own in. After a send has emptied the box, the
// address goes back in once nothing is queued; a box the operator
// empties stays empty.
void UI_Constructor::serviceJttyDirectedLatch() {
    // [operator 2026-10-21, crash 17:10:50Z] Writing the box fires
    // textChanged -> updateButtonDisplay -> here again; the refill flag was
    // cleared only after the write, so every nested pass refilled again
    // until the stack overflowed. State is settled BEFORE the box is
    // written, and a nested pass returns at once.
    static bool busy = false;
    if (busy) return;
    busy = true;
    auto const done = qScopeGuard([] { busy = false; });
    auto *b = ui->queryButton;
    bool const jm = jttyMode();
    QString const call = callsignSelected();
    if (b->isChecked() && (!jm || operatingDial() != m_jttyLatchDial))
        b->setChecked(false);                // -> jttyDirectedLatchToggled(false)
    if (b->isCheckable() != jm) b->setCheckable(jm);
    if (!b->isChecked()) return;
    if (isMessageQueuedForTransmit() || ui->extFreeTextMsgEdit->isReadOnly())
        return;
    QString const box = ui->extFreeTextMsgEdit->toPlainText();
    bool const refill = m_jttyLatchRefill && box.trimmed().isEmpty();
    m_jttyLatchRefill = false;
    if (call != m_jttyLatchCall) {
        QString const old = m_jttyLatchCall;
        m_jttyLatchCall = call;
        jttyLatchTakeAddress(old);
        jttyLatchPutAddress(call);
        return;
    }
    // [operator 2026-10-21, 17:44-17:46Z: "W9NWR WM8Q" sent alone three
    // times, and a newline before the address] The refill ran while the
    // send was still finishing; the type-ahead (prepareNextMessageFrame)
    // sends a box that is CHANGED and non-empty, and prepends a newline to
    // it. The address goes back only once transmitting has stopped, and is
    // marked as not-new text, so the type-ahead never sends it on its own.
    if (refill && !m_transmitting && !ui->startTxButton->isChecked()) {
        jttyLatchPutAddress(call);
        ui->extFreeTextMsgEdit->setClean();
    } else if (refill) {
        m_jttyLatchRefill = true; // next pass
    }
}
#endif

void UI_Constructor::on_queryButton_pressed() {
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] In JTTY mode the button places the address
    // "<CALL> <MYCALL> " and nothing else; the Saved menu's macros fill
    // in the rest. No menu (a menu left on the button from a JS8
    // frequency would pop by itself).
    if (jttyMode()) {
        // [TODO #314] the button is a latch here: the press does nothing
        // itself; the toggle that follows the click does the work
        // (jttyDirectedLatchToggled).
        ui->queryButton->setMenu(nullptr);
        return;
    }
#endif
    QMenu *menu = ui->queryButton->menu();
    if (!menu) {
        menu = new QMenu(ui->queryButton);
    }
    menu->clear();

    buildQueryMenu(menu, callsignSelected());

    ui->queryButton->setMenu(menu);
    ui->queryButton->showMenu();
}

void UI_Constructor::on_macrosMacroButton_pressed() {
    QMenu *menu = ui->macrosMacroButton->menu();
    if (!menu) {
        menu = new QMenu(ui->macrosMacroButton);
    }
    menu->clear();

    buildSavedMessagesMenu(menu);

    ui->macrosMacroButton->setMenu(menu);
    ui->macrosMacroButton->showMenu();
}

void UI_Constructor::on_deselectButton_pressed() { clearCallsignSelected(); }

void UI_Constructor::on_tableWidgetRXAll_cellClicked(int row, int /*col*/) {
    // [audit M1(b)] the selected band row (offset mode) is aging-exempt
    scheduleSelectionRedraw();
    ui->tableWidgetCalls->blockSignals(true);
    ui->tableWidgetCalls->selectionModel()->select(
        ui->tableWidgetCalls->selectionModel()->selection(),
        QItemSelectionModel::Deselect);
    ui->tableWidgetCalls->blockSignals(false);

    displayCallActivity();

    auto item = ui->tableWidgetRXAll->item(row, BAOffset);
    if (!item) return;

    int offset = item->data(Qt::UserRole).toInt();
    // Read submode from the row's speed column (set by displayBandActivity)
    auto speedItem = ui->tableWidgetRXAll->item(row, BASpeed);
    int rowSubmode = speedItem ? speedItem->data(Qt::UserRole).toInt() : -1;

    qWarning() << "[UI] click band activity: row=" << row << "offset=" << offset
               << "rowSubmode=" << rowSubmode
               << "speedText=" << (speedItem ? speedItem->text() : "null");

#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] A JTTY row names no sender; the operator
    // picks one from the callsigns on the line ("DE xxxx" first), and
    // the line is assigned to that call.
    if (rowSubmode == Varicode::JS8CallJTTY) {
        // [operator 2026-10-13, NP2GG/KZ9V] In callsign mode a STATION
        // row is the station: its call is selected, no pick, no menu.
        // Several station rows share one offset there, and the pick
        // keyed by offset alone took the first row at it (WA4CQG for a
        // click on NP2GG's row, log 21:58). The pick remains for an
        // unknown row (blank call) and for offset mode.
        QString rowCall;
        if (bandListByCall())
            if (auto *ci = ui->tableWidgetRXAll->item(row, BACallsign))
                rowCall = ci->data(Qt::UserRole).toString();
        QString rowText;
        if (auto *mi = ui->tableWidgetRXAll->item(row, BAMessage))
            rowText = mi->text();
        bool obvious = false;
        QStringList const calls = jttyCallsOnLine(rowText, &obvious);
        // [operator 2026-10-14] The click acts AT ONCE, as a JS8 row's
        // does, whenever the station is already known: a station row
        // (callsign mode), a line the operator picked before, or a line
        // that names its sender by a form (noted like a pick, no menu).
        // The table is no longer rebuilt under the cursor (#298), so Qt
        // sees double-clicks itself; only a line whose callsign menu
        // might open still waits out the double-click interval below.
        if (!m_jttyPickTimer.isActive()) {
            if (!rowCall.isEmpty()) {
                selectCallsign(rowCall);
                return;
            }
            if (QString const picked = m_jttyRowCall.value(offset);
                !picked.isEmpty()) {
                selectCallsign(picked);
                return;
            }
            if (obvious) {
                m_jttyPickCall.clear();
                applyJttyPick(offset); // the form sender: no menu opens
                return;
            }
        }
        if (!calls.isEmpty() || !rowCall.isEmpty()) {
            // A line whose callsign menu might open waits out the
            // double-click interval: the menu must not pop up between the
            // two presses. A second click on the same row while armed is
            // the double-click (kept from #298's workaround as a backstop;
            // with the table no longer rebuilt every second Qt reports it
            // too). A double-click cancels the timer, runs its own
            // action, then picks.
            if (m_jttyPickTimer.isActive() && m_jttyPickOffset == offset &&
                m_jttyPickCall == rowCall) {
                on_tableWidgetRXAll_cellDoubleClicked(row, BAMessage);
                return;
            }
            m_jttyPickOffset = offset;
            m_jttyPickCall = rowCall;
            m_jttyPickTimer.start(QApplication::doubleClickInterval());
            return;
        }
        // [audit M9, operator 2026-10-14] A JTTY row with no callsign at
        // all ("TU 73 GL") selects the row and no station. It used to
        // fall through to the JS8 fallback below, which took the JS8
        // station heard nearest the offset -- a JTTY message is never
        // attributed to a JS8 station seen nearby.
        clearSelection(true /* keepBandRow */);
        return;
    }
#endif

    // [bandcall] In callsign mode the row IS the station -- no
    // positional mapping or text parsing needed. [unkrow] A blank
    // Callsign cell is an unknown row: no station to select, but
    // the ROW selection stays (its identity is the offset), so the
    // operator can watch it and its frames stay aging-exempt.
    if (bandListByCall()) {
        QString rowCall;
        if (auto *ci = ui->tableWidgetRXAll->item(row, BACallsign))
            rowCall = ci->data(Qt::UserRole).toString();
        // [dblclickspeed 2026-09-30, operator ruling] A single click
        // SELECTS; it no longer changes the speed. Only a double-click
        // here or on the callsign list does -- see cellDoubleClicked.
        if (!rowCall.isEmpty())
            selectCallsign(rowCall);
        else
            clearSelection(true /* keepBandRow */);
        return;
    }

    // Find callsign from sub-divided Message(s) column
    QString call;
    int msgCol = BAMessage;
    auto msgItem = ui->tableWidgetRXAll->item(row, msgCol);

    if (msgItem) {
        // Try sub-region detection first (grouped callsigns)
        auto groups = msgItem->data(Qt::UserRole).toList();
        if (groups.size() > 1) {
            // Get mouse X relative to the Message(s) cell
            QPoint cursorPos = ui->tableWidgetRXAll->viewport()->mapFromGlobal(QCursor::pos());
            int cellLeft = ui->tableWidgetRXAll->columnViewportPosition(msgCol);
            int cellWidth = ui->tableWidgetRXAll->columnWidth(msgCol);
            int mouseX = cursorPos.x() - cellLeft;
            call = BandActivityMessageDelegate::callsignAtPosition(groups, cellWidth, mouseX);
        }

        // Fallback: parse from concatenated text (single group or no groups)
        if (call.isEmpty()) {
            QString rowText = msgItem->text();
            if (!rowText.isEmpty()) {
                // [#240 layer 1b, 2026-10-02] The sender is the FIRST
                // "CALL: " in the row, validated by the one shape
                // authority -- not the LAST colon with a loose letter+
                // digit test, which took "JS8MESH:" from a mesh body.
                for (int i = 0; i < rowText.length() && call.isEmpty(); ++i) {
                    if (rowText[i] != ':')
                        continue;
                    int ws = i - 1;
                    while (ws >= 0 && (rowText[ws].isLetterOrNumber() || rowText[ws] == '/'))
                        --ws;
                    ++ws;
                    QString const cand = rowText.mid(ws, i - ws).trimmed();
                    if (cand.length() >= 3 && cand.length() <= 15 &&
                        Varicode::isValidCallsign(cand, nullptr) &&
                        cand != m_config.my_callsign())
                        call = cand;
                }
                if (call.isEmpty()) {
                    QString first = rowText.trimmed().split(' ').first();
                    if (first.length() >= 3 && first.length() <= 10 &&
                        Varicode::isValidCallsign(first, nullptr) &&
                        first != m_config.my_callsign())
                        call = first;
                }
            }
        }
    }

    // Fallback: m_callActivity by offset (standard JS8Call behavior)
    if (call.isEmpty()) {
        int threshold = rowSubmode >= 0 ? JS8::Submode::rxThreshold(rowSubmode) : 10;
        for (auto const &key : m_callActivity.keys()) {
            auto const &d = m_callActivity[key];
            if (abs(d.offset - offset) <= threshold) {
                call = d.call;
                break;
            }
        }
    }

    // [dblclickspeed 2026-09-30] single click selects only; speed is the
    // double-click's job (below).
    if (!call.isEmpty())
        selectCallsign(call);
    else
        clearSelection();
}

void UI_Constructor::on_tableWidgetRXAll_cellDoubleClicked(int row, int col) {
#ifdef JS8_ENABLE_JTTY
    // Reached from Qt's own double-click or from the second click of a
    // pair the table rebuild hid from Qt (#298). Either way the first
    // click's deferred pick is cancelled first, so the single click
    // inside the action below arms it afresh instead of seeing an
    // armed pick on its own offset and recursing into this function.
    m_jttyPickTimer.stop();
    m_jttyPickOffset = -1;
#endif
    bandActivityDoubleClick(row, col);
#ifdef JS8_ENABLE_JTTY
    // The single click inside the action above armed the deferred pick
    // for a JTTY row; run it now, after the double-click's own action,
    // instead of letting the timer fire.
    if (m_jttyPickTimer.isActive()) {
        m_jttyPickTimer.stop();
        int const offset = m_jttyPickOffset;
        m_jttyPickOffset = -1;
        applyJttyPick(offset);
    }
#endif
}

void UI_Constructor::bandActivityDoubleClick(int row, int col) {
    on_tableWidgetRXAll_cellClicked(row, col);

    // [bandcall] Offset from UserRole, not the display text -- the
    // old " Hz" text parse broke under minimal column labels.
    auto item = ui->tableWidgetRXAll->item(row, BAOffset);
    if (!item) return;
    int offset = item->data(Qt::UserRole).toInt();

    // switch to the offset of this row (inhibit if too low — likely noise)
    if (qsyOffsetAllowed(offset))
        setFreqOffsetForRestore(offset, false);

    // print the history in the main window...
    // Read submode from the row's speed column to filter by mode
    auto speedItem = ui->tableWidgetRXAll->item(row, BASpeed);
    int rowSubmode = speedItem ? speedItem->data(Qt::UserRole).toInt() : -1;
    bool rowIsFT2 = (rowSubmode == Varicode::JS8CallFT2);

    // [dblclickspeed 2026-09-30, operator ruling] "Only a double-click on
    // the callsign list and the band activity should change speed." The
    // single click above selected the station and left the speed alone;
    // THIS is where the row's speed is adopted. Build 492 had it on every
    // click and accepted "exploratory clicks move the speed" as the cost;
    // that cost is no longer accepted. Same call selectCallsign used to
    // make for us -- nothing else moves.
    // [audit M11, operator 2026-10-14] ...except in JTTY mode, where the
    // speed is fixed: the call list's double-click skips it there too.
    // Adopting a JS8 row's speed left JTTY mode, which only the Mode menu
    // may do.
    if (rowSubmode >= 0 && !jttyMode())
        autoSwitchMode(rowSubmode);

    // [bandcall] Callsign mode: the history is the STATION's frames,
    // gathered across every offset bucket and both submode classes
    // (operator ruling), attributed by the same shared prefix parse
    // the renderer uses, chronological, aging-filtered.
    if (bandListByCall()) {
        QString rowCall;
        if (auto *ci = ui->tableWidgetRXAll->item(row, BACallsign))
            rowCall = ci->data(Qt::UserRole).toString();
        // [unkrow] A blank Callsign cell is an UNKNOWN row: its
        // history is the unattributed frames of its own offset
        // bucket (rowCall empty matches empty attribution below,
        // restricted to that bucket).
        bool const unknownRow = rowCall.isEmpty();

        QList<ActivityDetail> mine;
        for (auto it = m_bandActivity.constBegin();
             it != m_bandActivity.constEnd(); ++it) {
            if (unknownRow && it.key() != offset)
                continue;
            QString lastCall;
            for (auto const &d : it.value()) {
                QString const c = frameFromCall(d.text, d.bits);
                if (!c.isEmpty())
                    lastCall = c;
                // [bandcall2] same orphan fallback as the renderer:
                // no sender known in this bucket -> nearest station
                // by offset.
                QString const effective =
                    lastCall.isEmpty()
                        ? mostLikelyCallAtOffset(d.offset, d.submode)
                        : lastCall;
                if (effective == rowCall)
                    mine.append(d);
            }
        }
#ifdef JS8_ENABLE_JTTY
        // [operator 2026-10-13] ...and the station's JTTY messages,
        // which live in their own map, attributed by the same rule the
        // renderer uses (an unknown row: the sender-less messages of
        // its own line).
        for (auto it = m_jttyActivity.constBegin();
             it != m_jttyActivity.constEnd(); ++it) {
            if (unknownRow && it.key() != offset)
                continue;
            // [jttycont] listed by callsign, the 5 s continuation rule
            QStringList const senders =
                jttyLineSenders(it.value(), it.key(), bandListByCall());
            for (int i = 0; i < it.value().size(); ++i)
                if (senders.at(i) == rowCall)
                    mine.append(it.value().at(i));
        }
#endif
        std::stable_sort(mine.begin(), mine.end(),
                         [](ActivityDetail const &a,
                            ActivityDetail const &b) {
                             return a.utcTimestamp < b.utcTimestamp;
                         });

        int activityAging = m_config.activity_aging();
        QDateTime now = DriftingDateTime::currentDateTimeUtc();
        QDateTime firstActivity = now;
        QString activityText;
        bool isLast = false;
        int activitySubmode = rowSubmode;
        // [TODO #307, operator 2026-10-18] Only the station's LATEST
        // message, on its own line at its own time: a message that ended
        // (Last) is dropped when another one begins. The whole history
        // used to print as one line stamped with its first message's time.
        bool newMessage = true;
        // [jttyband 2026-10-20] the latest message still ARRIVING (a JTTY
        // item without Last): nothing is printed -- it is already growing
        // in the window, and printing it froze a partial copy there
        bool jttyInProgress = false;
        foreach (auto d, mine) {
            if (activityAging &&
                d.utcTimestamp.secsTo(now) / 60 >= activityAging) {
                continue;
            }
            if (newMessage) {
                activityText.clear();
                firstActivity = d.utcTimestamp;
            }
            activityText.append(d.text);
            activitySubmode = d.submode;

            isLast = (d.bits & Varicode::JS8CallLast) ==
                     Varicode::JS8CallLast;
            if (isLast) {
                activityText = QString("%1 %2 ")
                                   .arg(Varicode::rstrip(activityText))
                                   .arg(m_config.eot());
            }
            newMessage = isLast;
            jttyInProgress = d.submode == Varicode::JS8CallJTTY && !isLast;
        }

        qWarning() << "[UI] dblclick band activity (call mode): call="
                   << rowCall << "frames=" << mine.size()
                   << "textLen=" << activityText.length()
                   << "inProgress=" << jttyInProgress;

        if (!activityText.isEmpty() && !jttyInProgress) {
            displayTextForFreq(activityText, offset, firstActivity, false,
                               true, isLast, activitySubmode);
        }
        return;
    }

    // [operator 2026-10-13] A JTTY row's history is its own line in
    // the JTTY map, every message of it; the JS8 map has nothing at
    // that key. Same accumulation below: each JTTY message carries
    // Last, so the line prints as "msg1 EOT msg2 EOT ...".
    bool const rowIsJtty =
#ifdef JS8_ENABLE_JTTY
        (rowSubmode == Varicode::JS8CallJTTY);
#else
        false;
#endif
    QList<ActivityDetail> const source =
#ifdef JS8_ENABLE_JTTY
        rowIsJtty ? m_jttyActivity.value(offset) :
#endif
                    m_bandActivity.value(offset);

    qWarning() << "[UI] dblclick band activity: offset=" << offset
               << "rowSubmode=" << rowSubmode << "rowIsFT2=" << rowIsFT2
               << "jtty=" << rowIsJtty << "entries=" << source.size();

    int activityAging = m_config.activity_aging();
    QDateTime now = DriftingDateTime::currentDateTimeUtc();
    QDateTime firstActivity = now;
    QString activityText;
    bool isLast = false;
    int activitySubmode = rowSubmode;
    int included = 0, excluded = 0;
    bool newMessage = true; // [TODO #307] latest message only, as above
    bool jttyInProgress = false; // [jttyband] as above: nothing printed
    foreach (auto d, source) {
        // Only include entries matching the clicked row's mode
        if (!rowIsJtty && (d.submode == Varicode::JS8CallFT2) != rowIsFT2) {
            excluded++;
            continue;
        }
        included++;
        if (activityAging && d.utcTimestamp.secsTo(now) / 60 >= activityAging) {
            continue;
        }
        if (newMessage) {
            activityText.clear();
            firstActivity = d.utcTimestamp;
        }
        activityText.append(d.text);
        activitySubmode = d.submode;

        isLast = (d.bits & Varicode::JS8CallLast) == Varicode::JS8CallLast;
        if (isLast) {
            activityText = QString("%1 %2 ")
                               .arg(Varicode::rstrip(activityText))
                               .arg(m_config.eot());
        }
        newMessage = isLast;
        jttyInProgress = d.submode == Varicode::JS8CallJTTY && !isLast;
    }

    qWarning() << "[UI] dblclick result: included=" << included
               << "excluded=" << excluded << "activitySubmode=" << activitySubmode
               << "textLen=" << activityText.length()
               << "inProgress=" << jttyInProgress;

    if (!activityText.isEmpty() && !jttyInProgress) {
        displayTextForFreq(activityText, offset, firstActivity, false, true,
                           isLast, activitySubmode);
    }
}

QString UI_Constructor::generateCallDetail(QString selectedCall) {
    if (selectedCall.isEmpty()) {
        return "";
    }

    // heard detail
    QString hearing =
        m_heardGraphOutgoing.value(selectedCall).values().join(", ");
    QString heardby =
        m_heardGraphIncoming.value(selectedCall).values().join(", ");
    QStringList detail = {
        QString("<h1>%1</h1>").arg(selectedCall.toHtmlEscaped()),
        hearing.isEmpty() ? ""
                          : QString("<p><strong>HEARING</strong>: %1</p>")
                                .arg(hearing.toHtmlEscaped()),
        heardby.isEmpty() ? ""
                          : QString("<p><strong>HEARD BY</strong>: %1</p>")
                                .arg(heardby.toHtmlEscaped()),
    };

    return detail.join("\n");
}

void UI_Constructor::on_tableWidgetCalls_cellClicked(int row, int /*col*/) {
    ui->tableWidgetRXAll->blockSignals(true);
    ui->tableWidgetRXAll->selectionModel()->select(
        ui->tableWidgetRXAll->selectionModel()->selection(),
        QItemSelectionModel::Deselect);
    ui->tableWidgetRXAll->blockSignals(false);

    displayBandActivity();

    // Read the callsign from the clicked row. [dblclickspeed 2026-09-30,
    // operator ruling] A single click SELECTS; it no longer changes the
    // speed. Only a double-click here or on the band activity does.
    auto item = ui->tableWidgetCalls->item(row, 0);
    if (item) {
        auto call = item->data(Qt::UserRole).toString();
        if (!call.isEmpty())
            selectCallsign(call);
    }
}

void UI_Constructor::on_tableWidgetCalls_cellDoubleClicked(int row, int col) {
    on_tableWidgetCalls_cellClicked(row, col);

    auto call = callsignSelected();
#ifdef JS8_ENABLE_JTTY
    // [JTTY step 3, operator 2026-10-12] In JTTY mode the double-click
    // selects (above) and QSYs to the station's offset; no speed to
    // adopt (every row is JTTY, the buttons are off) and the outgoing
    // box is left alone -- the Directed-to button places the address.
    if (jttyMode()) {
        if (m_jttyCallActivity.contains(call)) {
            int const offset = m_jttyCallActivity.value(call).offset;
            if (qsyOffsetAllowed(offset))
                setFreqOffsetForRestore(offset, false);
        }
        return;
    }
#endif
    // [dblclickspeed 2026-09-30, operator ruling] The double-click is
    // where the station's speed is adopted; the single click above only
    // selected. Same lookup the single click used to make.
    if (m_callActivity.contains(call)) {
        int const stationSubmode = m_callActivity[call].submode;
        if (stationSubmode >= 0)
            autoSwitchMode(stationSubmode);
    }
    ui->extFreeTextMsgEdit->clear();
    addMessageText(call);

#if SHOW_MESSAGE_HISTORY_ON_DOUBLECLICK
    if (m_rxInboxCountCache.value(call, 0) > 0) {

        // TODO:
        // CommandDetail d = m_rxCallsignInboxCountCache[call].first();
        // m_rxCallsignInboxCountCache[call].removeFirst();
        //
        // processAlertReplyForCommand(d, d.relayPath, d.cmd);

        Inbox i(inboxPath());
        if (i.open()) {
            QList<Message> msgs;
            foreach (auto pair,
                     i.values("UNREAD", "$.params.FROM", call, 0, 1000)) {
                msgs.append(pair.second);
            }

            auto mp = new MessagePanel(this);
            mp->populateMessages(msgs);
            mp->show();

            ensureMessageDock();

            messageDock_->show();
            messageDock_->raise();

            auto pair = i.firstUnreadFrom(call);
            auto id = pair.first;
            auto msg = pair.second;
            auto params = msg.params();

            CommandDetail d;
            d.cmd = params.value("CMD").toString();
            d.extra = params.value("EXTRA").toString();
            d.freq = params.value("OFFSET").toInt();
            d.from = params.value("FROM").toString();
            d.grid = params.value("GRID").toString();
            d.relayPath = params.value("PATH").toString();
            d.snr = params.value("SNR").toInt();
            d.tdrift = params.value("TDRIFT").toFloat();
            d.text = params.value("TEXT").toString();
            d.to = params.value("TO").toString();
            d.utcTimestamp = QDateTime::fromString(
                params.value("UTC").toString(), "yyyy-MM-dd hh:mm:ss");
            d.utcTimestamp.setUtcOffset(0);

            msg.setType("READ");
            i.set(id, msg);

            m_rxInboxCountCache[call] =
                max(0, m_rxInboxCountCache.value(call) - 1);

            processAlertReplyForCommand(d, d.relayPath, d.cmd);
        }

    } else {
        addMessageText(call);
    }
#endif
}

void UI_Constructor::on_tuneButton_clicked(bool checked) {
    // [tunehold 2026-11-11, TODO #349] Tune is a transmission: refused while
    // TX is turned off, as Send is (by the operator, or held by the
    // Arbiter). Field 2026-11-03: two Tune presses went out while the
    // Arbiter held this station. The button, the menu item and the API's
    // RIG.SET_TUNE all arrive here. A Tune already on ends with TX off
    // (the halt's stopTxMechanical).
    if (checked && !m_tune && !ensureCanTransmit()) {
        QString const why = txOffReason();
        qWarning() << "[TX-CAUSE] tune refused:" << why;
        QSignalBlocker const blockButton(ui->tuneButton);
        QSignalBlocker const blockAction(ui->actionEnable_Tuning_Tone_TUNE);
        ui->tuneButton->setChecked(false);
        ui->actionEnable_Tuning_Tone_TUNE->setChecked(false);
        resetPushButtonToggleText(ui->tuneButton);
        showTxRefused(tr("Tune refused"), why);
        return;
    }
    // [tunemsg 2026-12-05, TODO #381, operator: "refuse tune while a message
    // waits"] Tune is refused while a message waits for its slot or is being
    // sent. WM8Q 2026-12-05 20:28:53Z: a Tune pressed 5 s after "@MAGTG SNR?"
    // was queued (key-up due 6.8 s later) keyed at once inside that message's
    // grant; the end of the Tune (end_tuning -> stopTxMechanical ->
    // resetMessage) then cleared the box and the queue, and the message never
    // went out, with nothing said. On the study line the same press also
    // took TX.PENDING back, so the Arbiter ended the message's grant 1 to 2 ms
    // before the key-up. The operator halts the message or lets it go, then
    // tunes. A Tune already on is not touched: its un-press passes.
    if (checked && !m_tune &&
        (isMessageQueuedForTransmit() || !m_txFrameQueue.isEmpty())) {
        QString const why = tr("a message is waiting or being sent");
        qWarning() << "[TX-CAUSE] tune refused:" << why;
        QSignalBlocker const blockButton(ui->tuneButton);
        QSignalBlocker const blockAction(ui->actionEnable_Tuning_Tone_TUNE);
        ui->tuneButton->setChecked(false);
        ui->actionEnable_Tuning_Tone_TUNE->setChecked(false);
        resetPushButtonToggleText(ui->tuneButton);
        showTxRefused(tr("Tune refused"), why);
        return;
    }
    static bool lastChecked = false;
    if (lastChecked == checked)
        return;
    lastChecked = checked;
    if (checked && m_tune == false) { // we're starting tuning so remember Tx
                                      // and change pwr to Tune value
        if (m_config.pwrBandTuneMemory()) {
            m_pwrBandTxMemory[m_lastBand] =
                ui->outAttenuation->value(); // remember our Tx pwr
            m_PwrBandSetOK = false;
            if (m_pwrBandTuneMemory.contains(m_lastBand)) {
                ui->outAttenuation->setValue(
                    m_pwrBandTuneMemory[m_lastBand].toInt()); // set to Tune pwr
            }
            m_PwrBandSetOK = true;
        }
    }
    if (m_tune) {
        tuneButtonTimer.start(250);
    } else {
        itone[0] = 0;
        on_monitorButton_clicked(true);
        m_tune = true;
        updateButtonDisplay(); // [tunebuttons] the action buttons grey at the press
    }
    Q_EMIT tune(checked);
}

void UI_Constructor::end_tuning() {
    tuneATU_Timer.stop(); // stop tune watchdog when stopping Tune manually
    // [BUILD 353 haltwrap2] Mechanical: tune-end is also reached by
    // the ATU watchdog timer — must not destroy ARQ session state.
    stopTxMechanical();
    // we're turning off so remember our Tune pwr setting and reset to Tx pwr
    if (m_config.pwrBandTuneMemory() || m_config.pwrBandTxMemory()) {
        m_pwrBandTuneMemory[m_lastBand] =
            ui->outAttenuation->value(); // remember our Tune pwr
        m_PwrBandSetOK = false;
        ui->outAttenuation->setValue(
            m_pwrBandTxMemory[m_lastBand].toInt()); // set to Tx pwr
        m_PwrBandSetOK = true;
    }
}

void UI_Constructor::stop_tuning() {
    tuneATU_Timer.stop(); // stop tune watchdog when stopping Tune manually
    on_tuneButton_clicked(false);
    ui->tuneButton->setChecked(false);
    m_isTimeToSend = false;
    m_tune = false;
}

void UI_Constructor::stopTuneATU() {
    on_tuneButton_clicked(false);
    m_isTimeToSend = false;
}

void UI_Constructor::resetPushButtonToggleText(QPushButton *btn) {
    bool checked = btn->isChecked();
    auto style = btn->styleSheet();
    if (checked) {
        style = style.replace("font-weight:normal;", "font-weight:bold;");
    } else {
        style = style.replace("font-weight:bold;", "font-weight:normal;");
    }
    btn->setStyleSheet(style);

#if PUSH_BUTTON_CHECKMARK
    auto on = "✓ ";
    auto text = btn->text();
    if (checked) {
        btn->setText(on + text.replace(on, ""));
    } else {
        btn->setText(text.replace(on, ""));
    }
#endif

#if PUSH_BUTTON_MIN_WIDTH
    int width = 0;
    QList<QPushButton *> btns;
    foreach (auto child, ui->buttonGrid->children()) {
        if (!child->isWidgetType()) {
            continue;
        }

        if (!child->objectName().contains("Button")) {
            continue;
        }

        auto b = qobject_cast<QPushButton *>(child);
        width = qMax(width, b->geometry().width());
        btns.append(b);
    }

    foreach (auto child, btns) {
        child->setMinimumWidth(width);
    }
#endif
}

// [BUILD 353 haltwrap] The mechanical TX stop — see the header
// comment. NO ARQ-terminal actions here, ever: routine inter-chunk
// cleanup killing the session means chunk 1 finishes, state tears
// down, the ACK arrives seconds later, and onAckReceived finds no
// SendState — the message stalls at one chunk forever (the original
// reason the old longterm-flag gate existed).
void UI_Constructor::stopTxMechanical()
{
    if (m_tune)
        stop_tuning();
    if (m_auto and !m_tuneup)
        auto_tx_mode(false);
    m_btxok = false;
    announceTxPending(false); // [txpending] halted: nothing waits now
    askEnd("message over or halted"); // [study askgrant]

    resetMessage();
}

void UI_Constructor::on_stopTxButton_clicked() // Stop Tx — OPERATOR halt
{
    haltAllOperator(QStringLiteral("HALT clicked"));
}

// [#253 txhalt 2026-09-17, operator ruling] The operator's halt, shared
// by the Halt button / Escape and by un-selecting "TX" in the upper
// right. Un-selecting TX used to run stopTxMechanical() only, which by
// design leaves every machine that can re-key alive (ARQ sessions
// above all): the current burst stopped and the next ARQ chunk or ACK
// keyed the radio again. Operator ruling: "un-selecting TX should be
// the same as Halt. it is a safety issue, one would assume it was an
// intentional halt." An antenna must not be energized again after the
// operator switched TX off. The cost, accepted with the ruling: a
// transfer in progress is CANCELLED, not paused -- re-checking TX does
// not resume it and the peer sees a failure.
void UI_Constructor::haltAllOperator(QString const &cause)
{
    qWarning() << "[TX-CAUSE] operator" << cause;
    haltAll(QStringLiteral("operator"));
}

void UI_Constructor::haltAll(QString const &by)
{
    // [BUILD 353 haltwrap] Reached by operator gestures (the Halt
    // button via Qt auto-connect, Escape, the TX-enable un-select,
    // all through haltAllOperator) and by a band change (#199
    // bandhalt), which logs its own [TX-CAUSE] line. All other
    // programmatic stops call stopTxMechanical() directly and can
    // no longer destroy ARQ session state (the old
    // m_stopTxButtonIsLongterm flag ritual had four callers that forgot
    // it — deleted). [haltcause] `by` used to be implied: a band
    // change logged 'operator "HALT clicked"' that nobody clicked.
    stopTxMechanical();

    // [autoroute] The banner says "Halt to cancel." -- so Halt
    // cancels the whole mode, not just the in-flight transmission.
    if (m_autoRouteActive)
        autoRouteCancel();
    // [apihalt, field 2026-09-01] ...and a bare API-driven attempt
    // (TX.REACH) equally: the WD4KAV run survived SIX operator
    // Halts, relaunching a move after each one ("something keeps
    // transmitting here") because only the mode flag was checked.
    else if (m_reach.active)
        reachStop(QStringLiteral("stopped by %1").arg(by));

    // Operator-initiated halt aborts any in-flight chunked-ARQ
    // session and clears all per-peer state (incl. MSG-cmd flags).
    // Done after resetMessage (in stopTxMechanical) so the TX queue
    // is already empty when Manager fires its sendFailed("halted")
    // for each pending send.
    if (m_chunkedArq) {
        // [BUILD 354 rxsession] haltAll drives the receive-session
        // machine to Idle, whose rxSessionChanged signal drops the
        // banner — no direct UI write here (single writer).
        m_chunkedArq->haltAll();
    }

    {
        if (m_hb_loop->isActive())
            qWarning() << "[HAIL-DIAG] loop cancelled: halt by" << by;
        m_hb_loop->onLoopCancel();
        m_cq_loop->onLoopCancel();
        // [BUILD 336 TODO #94] Operator-initiated Halt cancels the
        // audio-visual HAIL: clear the lifecycle flag and drop any
        // staged-but-unconsumed composite so it can't hijack the
        // next unrelated TX (an empty vector clears the Modulator's
        // one-shot override flag).
        if (m_visibleHailActive) {
            qWarning() << "[FT2-TX] Visible Hail: aborted, halt by" << by;
            m_visibleHailActive = false;
            if (m_modulator)
                m_modulator->setFullFrameBoltWaveform({});
            // [BUILD 336 TODO #87] Aborted remote-triggered hail
            // still restores the operator's original mode speed.
            restoreVisibleHailSubmodeIfPending();
        }
        // [BUILD 339 TODO #103] Halt also aborts a file transfer
        // waiting on the capability query. [2026-07-23 negophase]
        // haltAll() ends the Manager-side phase; this drops the
        // payload. Both go through the single writer.
        QByteArray const why = QStringLiteral("halt by %1").arg(by).toUtf8();
        abortCapabilityNegotiation(why.constData());
    }
}

void UI_Constructor::rigOpen() {
    rig_status_label.hide(); // [#332] a fresh open starts the watch over
    update_dynamic_property(ui->readFreq, "state", "warning");
    ui->readFreq->setText("CAT");
    ui->readFreq->setEnabled(true);
    m_config.transceiver_online();
    Q_EMIT m_config.sync_transceiver(true, true);
}

void UI_Constructor::on_readFreq_clicked() {
    if (m_transmitting)
        return;

    if (m_config.transceiver_online()) {
        Q_EMIT m_config.sync_transceiver(true, true);
    }
}

void UI_Constructor::setXIT(int audio_freq) {
    if (m_transmitting && !m_config.tx_qsy_allowed()) {
        qCWarning(mainwindow_js8) << "Ignoring change of audio freq to"
                                  << audio_freq << "as currently transmitting.";
        return;
    }

    // m_XIT is the frequency diff that will be added to the audio frequency
    // and subtracted from the radio frequency.
    // The new audio frequency is in the 1500 - 2000 Hz range,
    // the audio actually transmitted is 1500 - 2160 Hz (TURBO has 160 Hz
    // bandwith). This way, the unwanted triple audio frequency possibly
    // generated by audio distortions is safely beyond the TX audio bandwidth of
    // 3 kHz and will not result in transmission. Also, the 1500 - 2160 Hz range
    // should not be distorted or dampened by the TX's audio filter.
    if (m_config.split_mode()) {
        const int next_lower_multiple_of_500 = audio_freq - audio_freq % 500;
        m_XIT = 1500 - next_lower_multiple_of_500;
    } else {
        m_XIT = 0;
    }

    const int new_audio_frequency = audio_freq + m_XIT;

    if ((m_monitoring || m_transmitting) && m_config.is_transceiver_online() &&
        m_config.split_mode()) {
        // All conditions are met, reset the transceiver Tx dial frequency
        m_freqTxNominal = m_freqNominal - m_XIT;
        qCDebug(mainwindow_js8)
            << "For incoming AF" << audio_freq << "setting tx HF to"
            << m_freqTxNominal << "and new AF to" << new_audio_frequency;
        Q_EMIT m_config.transceiver_tx_frequency(m_freqTxNominal);
    }

    // Now set the audio Tx freq
    Q_EMIT transmitFrequency(new_audio_frequency);
}

void UI_Constructor::qsy(int const hzDelta) {
    setRig(m_freqNominal + hzDelta);
    setFreqOffsetForRestore(m_wideGraph->centerFreq(), false);

    // Adjust band activity frequencies.

    BandActivity bandActivity;

    for (auto [key, value] : m_bandActivity.asKeyValueRange()) {
        if (value.isEmpty())
            continue;

        auto const newKey = key - hzDelta;

        bandActivity[newKey] = value;
        bandActivity[newKey].last().offset -= hzDelta;
    }

    m_bandActivity.swap(bandActivity);

    // Adjust call activity frequencies.

    for (auto [key, value] : m_callActivity.asKeyValueRange()) {
        value.offset -= hzDelta;
    }

#ifdef JS8_ENABLE_JTTY
    // [audit L12, 2026-10-14] ...and the JTTY lines, the operator's picks
    // filed under their keys, and the JTTY stations' offsets: the same
    // shift, so a QSY that keeps the signals still keeps their lines.
    {
        BandActivity jtty;
        for (auto it = m_jttyActivity.constBegin(); it != m_jttyActivity.constEnd(); ++it) {
            auto items = it.value();
            for (auto &d : items) d.offset -= hzDelta;
            jtty[it.key() - hzDelta] = items;
        }
        m_jttyActivity.swap(jtty);
        QMap<int, QString> picks;
        for (auto it = m_jttyRowCall.constBegin(); it != m_jttyRowCall.constEnd(); ++it)
            picks[it.key() - hzDelta] = it.value();
        m_jttyRowCall.swap(picks);
        for (auto it = m_jttyCallActivity.begin(); it != m_jttyCallActivity.end(); ++it)
            it->offset -= hzDelta;
    }
#endif

    displayActivity(true);
}

void UI_Constructor::onDriftChanged(qint64 /*new_drift_ms*/) {
    // here we reset the buffer position without clearing the buffer
    // this makes the detected emit the correct k when drifting time
    qCDebug(mainwindow_js8) << "Processing drift change.";
    m_detector->resetBufferPosition();
}

void UI_Constructor::setFreqOffsetForRestore(int freq, bool shouldRestore) {
    changeFreq(freq);
    if (shouldRestore) {
        m_shouldRestoreFreq = true;
    } else {
        m_previousFreq = 0;
        m_shouldRestoreFreq = false;
    }
}

bool UI_Constructor::tryRestoreFreqOffset() {
    if (!m_shouldRestoreFreq || m_previousFreq == 0) {
        return false;
    }

    setFreqOffsetForRestore(m_previousFreq, false);
    return true;
}

void UI_Constructor::changeFreq(int const newFreq) {
    // Don't allow QSY if we've already queued a transmission,
    // unless we have that functionality enabled.

    if (isMessageQueuedForTransmit() && !m_config.tx_qsy_allowed())
        return;

    // TODO: jsherer - here's where we'd set minimum frequency again (later?)

    m_previousFreq = freq();
    setFreq(std::max(0, newFreq));

    displayDialFrequency();
}

void UI_Constructor::handle_transceiver_update(
    Transceiver::TransceiverState const &new_rig_state) {
    qCDebug(mainwindow_js8)
        << "UI_Constructor::handle_transceiver_update:" << new_rig_state;
    Transceiver::TransceiverState old_state{m_rigState};

    // GM8JCF: in stopTx2 we maintain PTT if there are still untransmitted JS8
    // frames and we are holding the PTT KN4CRD: if we're not holding the PTT we
    // need to check to ensure it's safe to transmit
    if (m_config.hold_ptt() ||
        (new_rig_state.ptt() &&
         !m_rigState
              .ptt())) // safe to start audio (caveat - DX Lab Suite Commander)
    {
        if (m_generateAudioWhenPttConfirmedByTX &&
            m_iptt) // waiting to Tx and still needed
        {
            qWarning() << "[FT2-TX] PTT confirmed, calling transmit()"
                        << "m_iptt=" << m_iptt;
            transmit();
        } else {
            if (m_nSubMode == Varicode::JS8CallFT2)
                qCDebug(mainwindow_js8) << "[FT2-TX] PTT update but NOT transmitting:"
                            << "genAudio=" << m_generateAudioWhenPttConfirmedByTX
                            << "m_iptt=" << m_iptt;
        }
        m_generateAudioWhenPttConfirmedByTX = false;
    } else {
        if (m_nSubMode == Varicode::JS8CallFT2 && new_rig_state.ptt())
            qWarning() << "[FT2-TX] PTT update SKIPPED: hold_ptt="
                        << m_config.hold_ptt()
                        << "newPtt=" << new_rig_state.ptt()
                        << "oldPtt=" << m_rigState.ptt();
    }
    bool const metersChanged = !new_rig_state.same_meters(m_rigState);
    m_rigState = new_rig_state;
    if (metersChanged) remotePushChanged(); // [TODO #316] to the phone now

    auto old_freqNominal = m_freqNominal;
    if (!old_freqNominal) {
        // always take initial rig frequency to avoid start up problems
        // with bogus Tx frequencies
        m_freqNominal = new_rig_state.frequency();
    }

    if (old_state.online() == false && new_rig_state.online() == true) {
        // initializing
        on_monitorButton_clicked(!m_config.monitor_off_at_startup());
        // [#253 txhalt] Applying the startup setting is NOT an operator
        // halt: set the button without firing the slot (which would now
        // log a halt and tear down machines that cannot exist this
        // early), and keep the mechanical stop for the disabled case.
        {
            QSignalBlocker const block(ui->monitorTxButton);
            ui->monitorTxButton->setChecked(
                !m_config.transmit_off_at_startup());
        }
        resetPushButtonToggleText(ui->monitorTxButton);
        if (m_config.transmit_off_at_startup())
            stopTxMechanical();
    }

    // [#249 unkeyed 2026-09-16] A frequency first reported while the
    // rig was keyed is held back from m_freqNominal (correct: with
    // fake-it split the keyed VFO carries the shifted TX frequency).
    // Inherited code (WSJT-X era, JS8Call initial commit) then never
    // re-evaluated it: the next update compared against old_state,
    // which had already absorbed the value, so a change made by another
    // application while the rig reported PTT (its own transmission
    // through flrig/OmniRig, or a change during ours on a backend that
    // reads while keyed) left the display following the rig and every
    // later TX writing the old frequency back. Symmetric counterpart:
    // the keyed->unkeyed transition evaluates the frequency exactly as
    // a change would. When nothing moved this is a no-op (every branch
    // below compares against the value it would set).
    bool const unkeyed = old_state.ptt() && !new_rig_state.ptt();
    if (new_rig_state.frequency() != old_state.frequency() ||
        new_rig_state.split() != m_splitMode || unkeyed) {
        m_splitMode = new_rig_state.split();
        if (!new_rig_state.ptt()) {
            m_freqNominal = new_rig_state.frequency();
            if (old_freqNominal != m_freqNominal) {
                m_freqTxNominal = m_freqNominal;
            }

            if (m_monitoring) {
                m_lastMonitoredFrequency = m_freqNominal;
            }
            if (m_lastDialFreq != m_freqNominal) {

                m_lastDialFreq = m_freqNominal;
                m_secBandChanged =
                    DriftingDateTime::currentMSecsSinceEpoch() / 1000;

                if (m_freqNominal != m_bandHoppedFreq) {
                    m_bandHopped = false;
                }

                if (new_rig_state.frequency() < 30000000u) {
                    write_frequency_entry("ALL.TXT");
                }

                if (m_config.spot_to_reporting_networks()) {
                    spotSetLocal();
                    pskSetLocal();
                    if (m_config.spot_to_aprs() ||
                        m_config.spot_to_aprs_relay()) {
                        aprsSetLocal();
                    }
                }
                statusChanged();
                m_wideGraph->setDialFreq(m_freqNominal / 1.e6f);
            }
        } else {
            m_freqTxNominal = new_rig_state.split()
                                  ? new_rig_state.tx_frequency()
                                  : new_rig_state.frequency();
        }
    }

    // ensure frequency display is correct
    // setRig();
    updateCurrentBand();
    // [entryoffset] the radio is on the dial an API move named with its
    // offset, and no entry change consumed the mark (same entry, or off the
    // list both sides): the move is complete
    if (m_offsetGivenDial && operatingDial() == m_offsetGivenDial)
        m_offsetGivenDial = 0;
    displayDialFrequency();
    update_dynamic_property(ui->readFreq, "state", "ok");
    ui->readFreq->setEnabled(false);
    ui->readFreq->setText(new_rig_state.split() ? "CAT/S" : "CAT");
}

// [TODO #332, field 2026-11-01] The rig path answers, but polls run
// longer than the poll interval or the rig reports no frequency: flrig on
// a deleted serial device after a USB re-enumeration answers every
// request from its cache 1 to 3.5 s late and Subspace showed dial 0 with
// no error (WM8Q's station; W5TTA's zero of the same day was a blocked
// open behind rigctld, not covered here, TODO 336). One label, one log line per
// transition; no automatic re-open here, that is rigOpen's job alone (the
// error box has Retry, and this label's tip says what to check).
void UI_Constructor::handle_transceiver_not_answering(bool stalled,
                                                      int seconds) {
    if (stalled) {
        if (rig_status_label.isHidden()) {
            qWarning() << "[RIG] not answering:" << m_config.rig_name()
                       << "polls late or without a frequency for" << seconds
                       << "s";
            update_dynamic_property(ui->readFreq, "state", "warning");
        }
        rig_status_label.setText(tr("Radio not answering (%1 s)").arg(seconds));
        rig_status_label.show();
    } else {
        if (!rig_status_label.isHidden()) {
            qWarning() << "[RIG] answering again after" << seconds << "s";
            update_dynamic_property(ui->readFreq, "state", "ok");
        }
        rig_status_label.hide();
    }
}

// [TODO #335, field 2026-11-01] The configured capture or playback
// device is gone (USB re-enumeration took the rig's codec with it).
// One label, one log line per transition. The streams are rebuilt in
// handle_audio_device_back, never under a send.
void UI_Constructor::handle_audio_device_gone(QString what, int seconds) {
    if (audio_status_label.isHidden())
        qWarning() << "[AUDIO] device gone:" << what;
    audio_status_label.setText(tr("Audio device gone (%1 s)").arg(seconds));
    audio_status_label.setToolTip(what);
    audio_status_label.show();
}

void UI_Constructor::handle_audio_device_back(QString what) {
    if (m_transmitting || m_tune || m_iptt) {
        return; // the watch asks again at its next poll
    }
    // Both streams ride the same hub: rebuild both, in audio-thread
    // queue order: capture reopened, playback retired, playback warmed
    // into KeepAlive, then the watch is told.
    Q_EMIT rebuildAudioInput();
    Q_EMIT rebuildAudioOutput();
    Q_EMIT warmStartAudioOutput(m_soundOutput, m_config.audio_output_channel());
    Q_EMIT audioDevicesRebuilt();
    qWarning() << "[AUDIO] device back:" << what
               << "; capture and playback rebuilt";
    audio_status_label.hide();
}

// [field 2026-11-20, W5TTA] The list of playback devices changed while the
// configured one stayed present: the playback stream is retired and a new
// one warmed, never under a send (the watch asks again at its next poll).
// The capture stream is left alone. See AudioDeviceWatch.h.
void UI_Constructor::handle_playback_devices_changed(QString what) {
    if (m_transmitting || m_tune || m_iptt) {
        return; // the watch asks again at its next poll
    }
    Q_EMIT rebuildAudioOutput();
    Q_EMIT warmStartAudioOutput(m_soundOutput, m_config.audio_output_channel());
    Q_EMIT audioDevicesRebuilt();
    qWarning() << "[AUDIO] playback devices changed (" << what
               << "); playback stream rebuilt";
}

void UI_Constructor::handle_transceiver_failure(QString const &reason) {
    rig_status_label.hide(); // [#332] the failure box takes over
    update_dynamic_property(ui->readFreq, "state", "error");
    ui->readFreq->setEnabled(true);
    // [BUILD 353 haltwrap2] Mechanical: a CAT hiccup mid-receive must
    // not destroy a half-assembled ARQ session.
    stopTxMechanical();
    rigFailure(reason);
}

void UI_Constructor::rigFailure(QString const &reason) {
    if (m_first_error) {
        // one automatic retry
        QTimer::singleShot(0, this, &UI_Constructor::rigOpen);
        m_first_error = false;
        return;
    }
    // [#326 rigbox, 2026-10-28] the box is SHOWN, not run: exec() nested
    // an event loop under which the transmit machine kept going, and a
    // failure arriving there re-entered this function and exec()'d the
    // same box again (the recursive-call line before the double free).
    // open() returns at once; the buttons are handled in
    // rigErrorBoxFinished. A failure while the box is showing only
    // refreshes its detail.
    m_rigErrorMessageBox.setDetailedText(reason);
    if (m_rigErrorMessageBox.isVisible()) {
        qWarning() << "[RIG] failure while the error box is showing:" << reason;
        return;
    }
    qWarning() << "[RIG] error box shown:" << reason;
    m_rigErrorMessageBox.open();
}

// [#326 rigbox] the Rig Control Error box's buttons, after it closed
void UI_Constructor::rigErrorBoxFinished(int) {
    auto const clicked_button = m_rigErrorMessageBox.clickedButton();
    if (clicked_button == m_configurations_button) {
        QTimer::singleShot(0, this, [this]() { ui->menuConfig->exec(QCursor::pos()); });
    } else {
        switch (m_rigErrorMessageBox.standardButton(clicked_button)) {
        case JS8MessageBox::Ok:
            m_config.select_tab(1);
            QTimer::singleShot(
                0, this, &UI_Constructor::on_actionSettings_triggered);
            break;

        case JS8MessageBox::Retry:
            QTimer::singleShot(0, this, &UI_Constructor::rigOpen);
            break;

        case JS8MessageBox::Cancel:
            QTimer::singleShot(0, this, &UI_Constructor::close);
            break;

        default:
            break; // squashing compile warnings
        }
    }
    m_first_error = true; // reset
}

void UI_Constructor::on_outAttenuation_valueChanged(int const a) {
    if (m_PwrBandSetOK) {
        if (!m_tune && m_config.pwrBandTxMemory())
            m_pwrBandTxMemory[m_lastBand] = a; // remember our Tx pwr
        if (m_tune && m_config.pwrBandTuneMemory())
            m_pwrBandTuneMemory[m_lastBand] = a; // remember our Tune pwr
    }

    // Slider interpreted as dB / 100.

    Q_EMIT outAttenuationChanged(a / 10.0);
}

void UI_Constructor::spotSetLocal() {
    Q_EMIT spotClientSetLocalStation(
        m_config.my_callsign(), m_config.my_grid(),
        replaceMacros(m_config.my_info(), buildMacroValues(), true));
}

void UI_Constructor::pskSetLocal() {
    Q_EMIT pskReporterSetLocalStation(
        m_config.my_callsign(), m_config.my_grid(),
        replaceMacros(m_config.my_info(), buildMacroValues(), true));
}

void UI_Constructor::aprsSetLocal() {
    Q_EMIT aprsClientSetLocalStation(
        "APJ8CL", QString::number(APRSISClient::hashCallsign("APJ8CL")));
}

void UI_Constructor::transmitDisplay(bool transmitting) {
    if (transmitting == m_transmitting) {
        if (transmitting) {
            ui->signal_meter_widget->setValue(0, 0);
            // [MONITOR-DURING-TX 2026-06-10 build 236]
            // Subspace (FT2) mode: keep monitor ON during our own TX
            // so the audio capture pipeline doesn't go through a
            // wake-up transient at stopTx → monitor-on transition.
            // Incoming ACKs arriving right after our chunk's TX-end
            // would otherwise lose their leading Costas sync samples
            // during the wake-up window (ARQ-style back-to-back
            // TX→RX timing exposes that gap).
            //
            // Legacy modes (Normal/Fast/Turbo/Slow): keep the
            // original behaviour — pause audio capture during own TX.
            // These modes have 15-30 s period cycles with the next
            // RX expected at the next period boundary; the wake-up
            // window after TX-end is negligible compared to the gap
            // before the next RX. Operator observation 2026-06-10:
            // keeping monitor on during TX is "not necessary or
            // desirable" for legacy modes.
            // [MONITOR-DURING-TX 2026-06-10 build 238]
            // Operator reported legacy-speed TXes "still leaving
            // recv on" after build 236's submode gate was added.
            // Log every TX-start so we can verify in the diag log
            // whether this branch is being reached and what the
            // submode value is at that moment. Two scenarios to
            // distinguish: (a) submode is somehow FT2 even when
            // operator is in a legacy mode (UI/state desync), or
            // (b) monitor pause is firing but something is re-
            // enabling capture elsewhere.
            if (m_nSubMode != Varicode::JS8CallFT2) {
                qWarning() << "[MONITOR] legacy-mode TX: pausing audio"
                              " capture; submode=" << m_nSubMode
                           << "m_monitoring=" << m_monitoring;
                if (m_monitoring)
                    monitor(false);
            }
            // [BUILD 356 quietlog] The FT2-mode "keeping audio
            // capture ON" line fired EVERY SECOND of every TX —
            // biggest single log consumer. The legacy-mode branch
            // above still logs (rare, state-changing). Behavior
            // unchanged: FT2 mode keeps capture on, silently.
            m_btxok = true;
        }
    }

    updateTxButtonDisplay();
}

void UI_Constructor::postDecode(bool is_new, QString const &) {
#if 0
  auto const& decode = message.trimmed ();
  auto const& parts = decode.left (22).split (' ', QString::SkipEmptyParts);
  if (parts.size () >= 5)
  {
      auto has_seconds = parts[0].size () > 4;
      m_messageClient->decode (is_new
                               , QTime::fromString (parts[0], has_seconds ? "hhmmss" : "hhmm")
                               , parts[1].toInt ()
                               , parts[2].toFloat (), parts[3].toUInt (), parts[4]
                               , decode.mid (has_seconds ? 24 : 22, 21)
                               , QChar {'?'} == decode.mid (has_seconds ? 24 + 21 : 22 + 21, 1)
                               , m_diskData);
  }
#endif

    if (is_new) {
        m_rxDirty = true;
    }
}

void UI_Constructor::tryNotify(QString const &key, int submode) {
    // The subspace-only checkbox filters *real decodes* by mode: when it's
    // set, we only play for FT2 submode. The test button in
    // Configuration > Notifications invokes tryNotify(key) with the default
    // submode=-1 ("no specific mode"), which previously made checked rows
    // never play from the test button. Treat submode=-1 as "not a
    // real-decode event" and bypass the filter so the test button always
    // previews the sound regardless of the checkbox.
    if (submode != -1 && m_config.notification_requires_subspace(key) &&
        submode != Varicode::JS8CallFT2) {
        return;
    }
    if (auto const path = m_config.notification_path(key); !path.isEmpty()) {
        emit playNotification(path);
    }
}

void UI_Constructor::displayTransmit() {
    // Transmit Activity
    update_dynamic_property(ui->startTxButton, "transmitting", m_transmitting);
    update_dynamic_property(ui->monitorTxButton, "transmitting",
                            m_transmitting);
}

bool UI_Constructor::presentlyWantHBReplies() {
    return canCurrentModeAckHeartbeat() &&
           ui->actionModeAutoreply->isChecked() &&
           ui->actionHeartbeatAcknowledgements->isChecked() &&
           m_messageBuffer.isEmpty() &&
           (!m_config.heartbeat_qso_pause() ||
            m_selectedCallsign.isEmpty());
}

void UI_Constructor::updateModeButtonText() {
    auto multi = ui->actionModeMultiDecoder->isChecked();
    auto autoreply = ui->actionModeAutoreply->isChecked();
    auto heartbeat =
        ui->actionModeJS8HB->isEnabled() && ui->actionModeJS8HB->isChecked();

    auto modeText = JS8::Submode::name(m_nSubMode);
    if (multi) {
        modeText += QString("+MULTI");
    }

    if (autoreply) {
        if (m_config.autoreply_confirmation()) {
            modeText += QString("+AUTO+CONF");
        } else {
            modeText += QString("+AUTO");
        }
    }

    if (heartbeat) {
        // FT2/Subspace renames the HB cadence to "HAIL" — same wire
        // semantics (presence beacon) but matches the button label
        // the operator already sees in Subspace mode and the
        // "Enable HAIL Presence Beacon" menu wording at line 4665-4668.
        // HAIL is a non-reply protocol (presence broadcast, no ACK
        // expected), so we never decorate it with "+ACK" even when
        // presentlyWantHBReplies() is true — that ACK toggle only
        // affects classic HB cadence in Normal/Fast/Turbo/Slow.
        bool const isHail = (m_nSubMode == Varicode::JS8CallFT2);
        if (isHail) {
            modeText += QStringLiteral("+HAIL");
        } else if (presentlyWantHBReplies()) {
            modeText += QStringLiteral("+HB+ACK");
        } else {
            modeText += QStringLiteral("+HB");
        }
    }

    // Auto Repeat Request (ARQ) status — drives ChunkedArq routing in
    // any submode; visible here so the operator sees it alongside the
    // other mode flags (+MULTI, +AUTO, +HAIL/+HB). The toggle action
    // keeps its legacy internal name `actionModeReplicatorProtocol`
    // to preserve QSettings keys and Qt auto-slot-connection; the
    // operator-visible text is "Enable Auto Repeat Request (ARQ)".
    if (ui->actionModeReplicatorProtocol &&
        ui->actionModeReplicatorProtocol->isChecked()) {
        modeText += QStringLiteral("+ARQ");
    }
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] in JTTY mode the button simply says "JTTY"
    if (jttyMode())
        modeText = QStringLiteral("JTTY");
#endif

    ui->modeButton->setText(modeText);
}

// Helper: only set disabled if state actually changes (avoids flicker)
static void setDisabledIfChanged(QWidget *w, bool disabled) {
    if (w->isEnabled() == disabled)  // enabled == !disabled, so if equal, state differs
        w->setDisabled(disabled);
}

// [TODO.md #67 build 272] Live ARQ-gate evaluator. Mirrors the full
// TX-time gate logic at on_startTxButton_clicked (this file, around
// lines 3485-3629) so the ARQ button's armed visual matches what
// Send will actually do — not just whether a Call Activity row is
// picked. Const because it only reads widget / config / chunked-arq
// state. Called from updateButtonDisplay() and indirectly from the
// 100 ms text-debounce path. Keep this function and the TX-time
// block in sync as a pair; if either drifts, the button visual
// stops predicting actual behavior.
UI_Constructor::ArqGateState
UI_Constructor::evaluateArqGateForText(QString const &text) const {
    // [BUILD 341 policyGate] Thin wrapper: classification is the
    // PURE function ChunkedArq::classifyOutgoingText (one
    // normalization pipeline + policy tables encoding the TODO #105
    // chart; offline test matrix in scratchpad/arqgate_test.cpp).
    // This wrapper only adds peer resolution for the Armed / NoPeer
    // distinction. Classification outranks peer state: a command is
    // a command whether or not a callsign is selected.
    switch (ChunkedArq::classifyOutgoingText(text)) {
    case ChunkedArq::TextClass::DirectedCommand:
        return ArqGateState::NotArmed_DirectedCmd;
    case ChunkedArq::TextClass::ArqExempt:
    case ChunkedArq::TextClass::FreeText:
        break;
    }

    // [BUILD 341 sendPeer] Effective peer = the peer the FINAL
    // message will address at TX time, resolved by THE shared rule
    // ChunkedArq::effectivePeer (selected individual wins; @group /
    // invalid selection defers to the text's own addressee). The
    // startTx ARQ intercept and resolveArqFilePeer call the SAME
    // function — this gate must predict exactly what Send will do.
    QString const selected = const_cast<UI_Constructor *>(this)
                                 ->callsignSelected();
    return ChunkedArq::effectivePeer(selected, text).isEmpty()
               ? ArqGateState::NotArmed_NoPeer
               : ArqGateState::Armed;
}

// [BUILD 341] See header. Single source of truth: the ARQ gate's
// own classification decides menu auto-send.
void UI_Constructor::autoSendIfDirectedCmd() {
    QString const text =
        ui->extFreeTextMsgEdit->toPlainText().trimmed();
    if (text.isEmpty()) {
        return;
    }
    if (evaluateArqGateForText(text) ==
        ArqGateState::NotArmed_DirectedCmd) {
        qCDebug(mainwindow_js8)
            << "[DIRECTED-MENU] auto-sending directed command:"
            << text.left(40);
        toggleTx(true);
    }
}

void UI_Constructor::updateButtonDisplay() {
    // Treat an in-flight chunked-ARQ super-message as "transmitting"
    // for ALL the macro-button gates below. Between chunks
    // m_transmitting drops momentarily and isMessageQueuedForTransmit
    // returns false, which re-enabled REPLY / SNR / INFO / STATUS /
    // TYPING / HB / CQ / macros / query / deselect after each sub-
    // message (operator observed 2026-06-08, arq-uiLockSetup follow-up).
    // Baking arqBusy into the local isTransmitting flag holds them
    // all disabled for the entire ARQ session in one stroke without
    // touching each setDisabledIfChanged call.
    // [BUILD 343.3 rxLock REVISION 2026-07-21] The 2026-06-10 RX-no-
    // lock rule (macro buttons usable mid-RX, hasActiveTxSession()
    // only) was revised on 2026-07-20 to ALSO lock during an active
    // native RECEIVE: any macro auto-keys, and keying mid-collect
    // collides with our own ACKs and kills the transfer. That
    // revision reached the Speed/Mode gates in guiUpdate but MISSED
    // this shared isTransmitting flag — the actual gate for the whole
    // CQ..Saved macro row — so the buttons stayed live on RX. Fold
    // hasActiveRxWindow() in here to lock the entire row in one stroke
    // (the compose box stays editable on RX — that lock is arqBoxBusy,
    // TX-only, separate).
    // [tunebuttons 2026-12-05, TODO #381, operator: "When tuning, simply
    // disable the action buttons"] A Tune counts as transmitting here from
    // its press (m_tune), not only once the radio is keyed, and
    // on_tuneButton_clicked calls this at the press. Before, this function
    // ran once a second only while NOT transmitting, so during a Tune the
    // row stayed live until something else redrew it (WM8Q 2026-12-05: a
    // stored message could be chosen during a Tune; typing greyed the row).
    bool isTransmitting = m_tune || isMessageQueuedForTransmit() ||
                          (m_chunkedArq &&
                           (m_chunkedArq->hasActiveTxSession() ||
                            m_chunkedArq->hasActiveRxWindow())) ||
                          m_autoRouteActive; // [autoroute] ARQ-style lock
    // [arqgap 2026-08-30] The map's Auto-route button no longer greys
    // during ARQ: a greyed button was a dead click with no feedback
    // (operator). The button stays live and the owner's busy gate
    // answers any start request with the "Transfer already in
    // progress" toast, through the installed busy probe.

    auto selectedCallsign = callsignSelected(true);
    bool emptyCallsign = selectedCallsign.isEmpty();
    bool emptyInfo = m_config.my_info().isEmpty();
    bool emptyStatus = m_config.my_status().isEmpty();

    bool previous_hbButtonisLongterm = m_hbButtonIsLongterm;
    m_hbButtonIsLongterm = false;
    setDisabledIfChanged(ui->hbMacroButton, isTransmitting || !m_hbModeAvailable);
    m_hbButtonIsLongterm = previous_hbButtonisLongterm;

    bool previous_cqButtonisLongterm = m_cqButtonIsLongterm;
    m_cqButtonIsLongterm = false;
    setDisabledIfChanged(ui->cqMacroButton, isTransmitting);
    m_cqButtonIsLongterm = previous_cqButtonisLongterm;

    setDisabledIfChanged(ui->replyMacroButton, isTransmitting || emptyCallsign);
    setDisabledIfChanged(ui->snrMacroButton, isTransmitting || emptyCallsign);
    setDisabledIfChanged(ui->infoMacroButton, isTransmitting || emptyInfo);
    setDisabledIfChanged(ui->statusMacroButton, isTransmitting || emptyStatus);

    // [BUILD 298] "Send using ARQ" menu action — live enable/disable.
    // Replaces the prior m_arqButton armed-visual (no more blue
    // styled state; just enabled vs disabled). The action is
    // enabled exactly when an ARQ send would actually succeed: peer
    // resolvable, text non-empty, text not a directed cmd that ARQ
    // can't wrap (MSG / MSG TO: / relay > and freetext are armed;
    // SNR? / GRID? / standard directed cmds are not). Driven by the
    // same evaluateArqGateForText helper that prior arming used.
    if (m_sendArqAction) {
        QString const txText = ui->extFreeTextMsgEdit
            ? ui->extFreeTextMsgEdit->toPlainText() : QString();
        bool const hasText = !txText.trimmed().isEmpty();
        ArqGateState const gate = evaluateArqGateForText(txText);
        // [BUILD 314] Also enable when text is present but no peer
        // is selected — clicking the menu in that state fires a
        // "Select a call sign" dialog (mirrors the file-send case).
        // DirectedCmd stays disabled: those messages already have
        // their own send path and ARQ doesn't wrap them.
        bool const canSendArq = !isTransmitting && hasText &&
            (gate == ArqGateState::Armed ||
             gate == ArqGateState::NotArmed_NoPeer)
            // [JTTY, operator 2026-10-12] no ARQ transport at JTTY speed
            && m_nSubMode != Varicode::JS8CallJTTY;
        m_sendArqAction->setEnabled(canSendArq);
        // [BUILD 341] Live ARQ-validity indicator (Andy 2026-07-17,
        // testing aid): chevron RED when the box text classifies as
        // a directed command (ARQ would refuse it), black otherwise.
        // Stylesheet swapped only on state transitions.
        {
            // [#148 split Send] ARQ-validity tint (pale yellow on
            // the arrow half) is a DEBUG aid only: shown when the
            // JS8_DEBUG env var is set (same switch charted for the
            // no-internet test mode, TODO #159), and only while the
            // Send side is default-colored or disabled — never over
            // the checked-green / transmitting-red states. In normal
            // operation the arrow half always tracks the Send side.
            static bool const dbgTint =
                qEnvironmentVariableIsSet("JS8_DEBUG");
            bool const plainState =
                !ui->startTxButton->isChecked() &&
                ui->startTxButton->property("transmitting") != true;
            bool const tint =
                dbgTint && plainState && hasText &&
                gate == ArqGateState::NotArmed_DirectedCmd;
            if (tint != m_sendChevronRed) {
                m_sendChevronRed = tint;
                ui->startTxButton->setProperty("arqInvalid", tint);
                ui->startTxButton->style()->unpolish(ui->startTxButton);
                ui->startTxButton->style()->polish(ui->startTxButton);
            }
        }
    }
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] In JTTY mode the TYPING button is "TU 73"
    // (the typing indicator is a Subspace frame; a WSJT-X station
    // cannot read it), enabled exactly as REPLY and SNR are. The text
    // follows the mode both ways.
    if (jttyMode()) {
        if (ui->typingMacroButton->text() != QStringLiteral("TU 73")) {
            ui->typingMacroButton->setText(QStringLiteral("TU 73"));
            ui->typingMacroButton->setToolTip(tr("Send TU 73"));
        }
        setDisabledIfChanged(ui->typingMacroButton,
                             isTransmitting || emptyCallsign);
    } else {
        if (ui->typingMacroButton->text() != QStringLiteral("TYPING...")) {
            ui->typingMacroButton->setText(QStringLiteral("TYPING..."));
            ui->typingMacroButton->setToolTip(
                tr("Send typing indicator (Subspace mode only). Fastest "
                   "when callsign deselected but still on callsign "
                   "frequency."));
        }
    }
    // [operator 2026-10-19] JTTY-mode tooltips; JS8 mode keeps the .ui's
    // own (captured once, before anything here changes them).
    {
        static QString const js8QueryTip = ui->queryButton->toolTip();
        static QString const js8SnrTip = ui->snrMacroButton->toolTip();
        static QString const js8JTip = ui->modeBtnJTTY->toolTip();
        bool const jm = jttyMode();
        QString const call = callsignSelected();
        auto const tip = [](QWidget *w, QString const &t) {
            if (w && w->toolTip() != t) w->setToolTip(t);
        };
        tip(ui->queryButton,
            jm ? tr("Keep a directed prefix (to and from) on every message "
                    "except a CQ; click again to release")
               : js8QueryTip);
        tip(ui->snrMacroButton,
            !jm ? js8SnrTip
                : call.isEmpty() ? tr("Send a signal report")
                                 : tr("Send a signal report to %1").arg(call));
        tip(ui->modeBtnJTTY, jm ? tr("JTTY speed") : js8JTip);
    }
    if (!jttyMode())
#endif
    {
        // TYPING enabled if: Subspace mode, not transmitting, and either
        // a callsign is selected OR cursor is on the last decoded signal freq
        bool onPartnerFreq = false;
        if (emptyCallsign && m_nSubMode == Varicode::JS8CallFT2) {
            int myOffset = freq();
            int threshold = JS8::Submode::rxThreshold(m_nSubMode);
            for (auto const &cd : m_callActivity) {
                if (abs(cd.offset - myOffset) <= threshold) {
                    onPartnerFreq = true;
                    break;
                }
            }
        }
        setDisabledIfChanged(ui->typingMacroButton,
            isTransmitting || m_nSubMode != Varicode::JS8CallFT2
            || (emptyCallsign && !onPartnerFreq));
    }
#ifdef JS8_ENABLE_JTTY
    // [TODO #300, operator 2026-10-14] In JTTY mode "Saved" stays
    // enabled while transmitting: its entry is appended as type-ahead
    // (see buildSavedMessagesMenu) -- unless the box is locked against
    // type-ahead.
    setDisabledIfChanged(ui->macrosMacroButton,
                         isTransmitting &&
                             (!jttyMode() || ui->extFreeTextMsgEdit->isReadOnly()));
#else
    setDisabledIfChanged(ui->macrosMacroButton, isTransmitting);
#endif
    setDisabledIfChanged(ui->queryButton, isTransmitting || emptyCallsign);
    setDisabledIfChanged(ui->deselectButton, isTransmitting || emptyCallsign);
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-12] on a JTTY frequency the Send chevron (ARQ,
    // file, URL, ICS-213, AV hail -- all JS8 transports) is disabled.
    if (auto *chevron = ui->startTxButton->menu();
        chevron && chevron->isEnabled() == jttyMode())
        chevron->setEnabled(!jttyMode());
#endif

    // [#148] Normal Qt sizing: the button sizes to its text; the
    // action row's stretch spacers absorb the change.
#ifdef JS8_ENABLE_JTTY
    serviceJttyDirectedLatch(); // [TODO #314]
#endif
    remotePushChanged(); // [phone remote] the phone's top bar and buttons
    auto directedText = emptyCallsign ? QString("Directed")
                      : QString("Directed to %1").arg(selectedCallsign);
    if (ui->queryButton->text() != directedText) {
        ui->queryButton->setText(directedText);
        distributeActionRowWidths(); // [#148] text changed → re-fit
    }

    // update mode button text
    updateModeButtonText();
}

// [#148] See header. Called from the bar's resize (event filter) and
// after every dynamic text change. Naturals are the live sizeHints,
// so countdown/callsign text changes re-enter the algorithm
// automatically.
void UI_Constructor::distributeActionRowWidths() {
    struct Group {
        std::vector<QAbstractButton *> members;
    };
    Group groups[] = {
        {{ui->hbMacroButton, ui->cqMacroButton, ui->replyMacroButton,
          ui->snrMacroButton, ui->infoMacroButton,
          ui->statusMacroButton}},
        {{ui->typingMacroButton, ui->macrosMacroButton}},
        {{ui->queryButton, ui->deselectButton}},
        {{ui->startTxButton}},
    };

    // Natural width = what the button needs for its current text —
    // sizeHint, but never let a previously-set cap distort it: query
    // the hint with the cap lifted.
    auto const naturalOf = [](QAbstractButton *b) {
        int const keep = b->maximumWidth();
        b->setMaximumWidth(QWIDGETSIZE_MAX);
        int const n = b->sizeHint().width();
        if (keep != QWIDGETSIZE_MAX)
            b->setMaximumWidth(keep);
        return n;
    };

    // Pin minimums to naturals (the approved minimum-window state)
    // and measure the row's fixed overhead from the layout itself.
    int expandableCount = 0;
    for (auto &g : groups)
        for (auto *b : g.members) {
            int n = naturalOf(b);
            // [#148] Send NEVER changes width with its own text: the
            // countdown estimate depends on the SPEED selection, so
            // natural sizing made the speed buttons shift under the
            // operator's cursor mid-click (field 2026-08-17).
            // Reserve Send's worst-case text delta on top of the
            // current natural, so its width is speed-invariant.
            if (b == ui->startTxButton) {
                QFontMetrics const fm(b->font());
                n += std::max(
                    0, fm.horizontalAdvance(
                           QStringLiteral("Sending (99m 59s)")) -
                           fm.horizontalAdvance(b->text()));
            }
            // [#148] Directed likewise (operator 2026-08-17):
            // worst-case for a long compound call even while the
            // label reads bare "Directed" — selection changes must
            // not reflow the row. Deselect follows via the group
            // equalization. HB/CQ stay naturally sized (tolerated).
            if (b == ui->queryButton) {
                QFontMetrics const fm(b->font());
                n += std::max(
                    0, fm.horizontalAdvance(
                           QStringLiteral("Directed to WW9WWW/MM")) -
                           fm.horizontalAdvance(b->text()));
            }
            b->setMinimumWidth(n);
            ++expandableCount;
        }
    auto *bar = ui->macroHorizonalWidget;
    if (!bar->layout())
        return;
    int const avail = bar->width();
    int const minNeeded = bar->layout()->minimumSize().width();
    int extra = std::max(0, avail - minNeeded);

    // Split the extra across groups proportional to member count.
    for (auto &g : groups) {
        int const k = static_cast<int>(g.members.size());
        int share = extra * k / expandableCount;
        // Water-fill: find the common width c with
        // sum(max(natural_i, c)) == sum(natural_i) + share.
        std::vector<int> nat;
        nat.reserve(k);
        int natSum = 0;
        for (auto *b : g.members) {
            nat.push_back(b->minimumWidth());
            natSum += nat.back();
        }
        int budget = natSum + share;
        // Binary search c over a sane range.
        int lo = *std::min_element(nat.begin(), nat.end());
        int hi = lo + budget; // generous upper bound
        while (lo < hi) {
            int const c = (lo + hi + 1) / 2;
            long long need = 0;
            for (int n : nat)
                need += std::max(n, c);
            if (need <= budget)
                lo = c;
            else
                hi = c - 1;
        }
        int const c = lo;
        for (size_t i = 0; i < g.members.size(); ++i) {
            int const target = std::max(nat[i], c);
            if (g.members[i]->maximumWidth() != target)
                g.members[i]->setMaximumWidth(target);
        }
    }
}

void UI_Constructor::updateHBButtonDisplay() {
    if (m_hb_loop->isActive()) {
        QDateTime now = DriftingDateTime::currentDateTimeUtc();
        QDateTime nextHeartbeat = m_hb_loop->nextActivity();
        long secs = std::lround(now.msecsTo(nextHeartbeat) / 1000.0);

        bool isHail = (m_nSubMode == Varicode::JS8CallFT2);
        QString hbBase = isHail ? "HAIL"
            : (presentlyWantHBReplies() ? "HB + ACK" : "HB");

        if (secs > 0) {
            ui->hbMacroButton->setText(
                QString("%1 (%2)").arg(hbBase).arg(secs));
        } else {
            ui->hbMacroButton->setText(QString("%1 (now)").arg(hbBase));
        }
    } else {
        if (m_nSubMode == Varicode::JS8CallFT2) {
            ui->hbMacroButton->setText("HAIL");
        } else if (presentlyWantHBReplies()) {
            ui->hbMacroButton->setText("HB + ACK");
        } else {
            ui->hbMacroButton->setText("HB");
        }
    }
    ui->hbMacroButton->setToolTip(
#ifdef JS8_ENABLE_JTTY
        jttyMode() ? QStringLiteral("JS8 mode only") : // [operator 2026-10-19]
#endif
        m_nSubMode == Varicode::JS8CallFT2
        ? "Send hailing message (1 or 2 frames, configurable, no reply)"
        : "Send heartbeat with grid square");
    distributeActionRowWidths(); // [#148] text changed → re-fit
}

void UI_Constructor::updateCQButtonDisplay() {
    if (m_cq_loop->isActive()) {
        QDateTime now = DriftingDateTime::currentDateTimeUtc();
        QDateTime nextCQ = m_cq_loop->nextActivity();
        long secs = std::lround(now.msecsTo(nextCQ) / 1000.0);
        // qCDebug(mainwindow_js8)
        //         << "updateCQButtonDisplay, signal due at" << nextCQ
        //         << "so" << secs << "s to go";
        if (secs > 0) {
            ui->cqMacroButton->setText(QString("CQ (%1)").arg(secs));
        } else {
            // Dead code?
            ui->cqMacroButton->setText("CQ (now)");
        }
    } else {
        ui->cqMacroButton->setText("CQ");
        // qCDebug(mainwindow_js8) << "updateCQButtonDisplay while m_cq_loop is
        // off";
    }
    distributeActionRowWidths(); // [#148] text changed → re-fit
}

void UI_Constructor::updateTextDisplay() {
    bool canTransmit = ensureCanTransmit();
    bool isTransmitting = isMessageQueuedForTransmit();
    bool emptyText = ui->extFreeTextMsgEdit->toPlainText().isEmpty();

    // Disable Send when nothing to send (only update if state changed to avoid flash)
    // [BUILD 343.3 rxLock] …and during an active V3 receive: the box
    // stays editable (compose while receiving), but Send waits —
    // that's the banner's literal promise ("WAIT TO SEND"). Protocol
    // ACKs bypass this button, so responses still flow.
    bool const rxHold =
        m_chunkedArq && m_chunkedArq->hasActiveRxWindow();
    // [#148 split Send] Route through the send-SIDE state, never the
    // widget: whole-widget disable killed the arrow half's menu
    // (field 2026-08-17, empty-box case — this was the one disable
    // site the conversion sweep missed).
    setSendSideEnabled(!(!canTransmit || isTransmitting || emptyText ||
                         rxHold));
    // [FILE-XFER build 283] Chevron button stays enabled full-time
    // for discoverability — the operator can always open the menu
    // and see what send-options exist. Gating moves to the menu
    // *action*. We intentionally drop the emptyText / frame-count
    // gates that apply to Send: file send doesn't read from the
    // outgoing widget, so an empty box is a legitimate starting
    // state. The remaining gates (canTransmit, !isTransmitting)
    // cover "callsign selected" + "not currently TXing".
    if (m_sendFileAction) {
        // [BUILD 309 TODO #70(a)] Also disable during an in-flight ARQ
        // super-message so the operator can't kick off a second
        // chunked-ARQ session on top of one already running.
        // [BUILD 343.3 rxLock] Both directions now: can't start a
        // transfer while sending OR receiving one (the RX side is
        // busy keying ACKs; stop-and-wait is one session per peer).
        bool const arqSessionBusy =
            (m_chunkedArq && (m_chunkedArq->hasActiveTxSession() ||
                              m_chunkedArq->hasActiveRxWindow())) ||
            m_autoRouteActive; // [autoroute]
        // [JTTY, operator 2026-10-12] file and web link ride chunked
        // data, which has no JTTY transport
        bool const jttySpeed = (m_nSubMode == Varicode::JS8CallJTTY);
        m_sendFileAction->setEnabled(canTransmit && !isTransmitting &&
                                     !arqSessionBusy && !jttySpeed);
        syncIcs213ArqGate(); // [ICS213]
        if (m_sendWebLinkAction)
            m_sendWebLinkAction->setEnabled(
                canTransmit && !isTransmitting && !arqSessionBusy && !jttySpeed);
    }
    // [BUILD 331-visHailEpi8] Gate "Send audio-visual HAIL" menu item.
    // Disabled while a Visible Hail sequence is already in flight
    // (m_visibleHailActive) AND while an ARQ super-message is in
    // progress (don't interrupt either with another visible hail).
    // [BUILD 331-avHailGroupDialog] Group/@ALLCALL selection NO
    // LONGER disables the menu — instead the slot itself shows a
    // "Select a call sign" info dialog (matches the Send-ARQ /
    // Send-file pattern). Operators discover via the dialog, not
    // via a silently-greyed item.
    if (m_sendVisibleHailAction) {
        // [BUILD 331-avHailGate] Gate expanded to mirror Send-file
        // (!isTransmitting) AND catch RX-side ARQ traffic too
        // (hasActiveSession covers both m_sends and m_recv assemblies).
        // Rationale: an AV HAIL fires PTT and a 3-cycle sequence; must
        // not interrupt an in-flight ARQ super-message either direction.
        // [2026-07-23 negophase] hasActiveSession() is deliberately
        // NOT negotiation-aware (it drives TX-timing paths — see
        // ChunkedArq::beginNegotiation), so OR the phase in here: an
        // AV HAIL fires PTT and a 3-cycle sequence, which would key
        // straight over an outgoing QUERY ARQ?.
        bool const arqBusy =
            m_chunkedArq && (m_chunkedArq->hasActiveSession() ||
                             m_chunkedArq->isNegotiating());
        bool const visHailBusy = m_visibleHailActive;
        // [operator 2026-10-13] not at JTTY speed: the HAIL message is
        // a Subspace frame and the silhouette rides its own TX cycle
        bool const jttySpeedNow = (m_nSubMode == Varicode::JS8CallJTTY);
        m_sendVisibleHailAction->setEnabled(
            canTransmit && !isTransmitting && !arqBusy && !visHailBusy &&
            !jttySpeedNow);
    }
    // [BUILD 309 TODO #70(b) — FINAL] Chevron is a borderless ghost
    // button (styled at construction in UI_Constructor.cpp): always
    // enabled, always transparent background (matches action bar),
    // always dark arrow. No per-frame palette tracking — the
    // setPalette approach lagged Send's color changes badly. Menu
    // items inside the popup handle their own gating; the chevron
    // itself just opens the menu.
    // Chevron tooltip reflects current selection state so the
    // operator sees, without opening the menu, why file send is or
    // isn't ready. Cheap string compare avoids needless repaint.
    {
        bool const haveCall = !callsignSelected().trimmed().isEmpty();
        QString const tip =
#ifdef JS8_ENABLE_JTTY
            // [operator 2026-10-19] no ARQ or file send in JTTY mode
            jttyMode() ? QStringLiteral("Start transmitting") :
#endif
            haveCall
            ? QStringLiteral("Start transmitting. Arrow: send using "
                             "ARQ, send a file")
            : QStringLiteral("Start transmitting. Arrow: send using "
                             "ARQ, send a file (select call sign "
                             "first)");
        if (ui->startTxButton->toolTip() != tip) {
            ui->startTxButton->setToolTip(tip);
        }
    }

    if (m_txTextDirty) {
        // debounce frame and word count
        if (m_txTextDirtyDebounce.isActive()) {
            m_txTextDirtyDebounce.stop();
        }
        m_txTextDirtyDebounce.setSingleShot(true);
        m_txTextDirtyDebounce.start(100);
        m_txTextDirty = false;
    }
}

#if __APPLE__
#define USE_SYNC_FRAME_COUNT 0
#else
#define USE_SYNC_FRAME_COUNT 0
#endif

void UI_Constructor::refreshTextDisplay() {
    qCDebug(mainwindow_js8) << "refreshing text display...";
    auto text = ui->extFreeTextMsgEdit->toPlainText();

#if USE_SYNC_FRAME_COUNT
    auto frames = buildMessageFrames(text);

    QStringList textList;
    qCDebug(mainwindow_js8) << "frames:";
    foreach (auto frame, frames) {
        auto dt = DecodedText(frame.first, frame.second);
        qCDebug(mainwindow_js8) << "->" << frame << dt.message()
                                << Varicode::frameTypeString(dt.frameType());
        textList.append(dt.message());
    }

    auto transmitText = textList.join("");
    auto count = frames.length();

    // ugh...i hate these globals
    m_txTextDirtyLastSelectedCall = callsignSelected(true);
    m_txTextDirtyLastText = text;
    m_txFrameCountEstimate = count;
    m_txTextDirty = false;

    updateTextWordCheckerDisplay();
    updateTextStatsDisplay(transmitText, count);
    updateTxButtonDisplay();

#else
    // prepare selected callsign for directed message
    QString selectedCall = callsignSelected();

    // prepare compound
    QString mycall = m_config.my_callsign();
    QString mygrid = m_config.my_grid().left(4);
    bool forceIdentify = !m_config.avoid_forced_identify();
    bool forceData = false;

    BuildMessageFramesThread *t =
        new BuildMessageFramesThread(mycall, mygrid, selectedCall, text,
                                     forceIdentify, forceData, m_nSubMode);

    connect(t, &BuildMessageFramesThread::finished, t, &QObject::deleteLater);
    connect(t, &BuildMessageFramesThread::resultReady, this,
            [this, text](QString transmitText, int frames) {
                // ugh...i hate these globals
                m_txTextDirtyLastSelectedCall = callsignSelected(true);
                m_txTextDirtyLastText = text;
                m_txFrameCountEstimate = frames;
                m_txTextDirty = false;

                updateTextWordCheckerDisplay();
                updateTextStatsDisplay(transmitText, m_txFrameCountEstimate);
                updateTxButtonDisplay();
                // [TODO.md #67 build 272] Re-evaluate the broader UI
                // button state (specifically the ARQ button's
                // armed/not-armed visual) now that text has stabilized.
                // updateButtonDisplay calls evaluateArqGateForText
                // against the current widget contents and restyles the
                // ARQ button only if the resulting style differs from
                // the current one (no per-keystroke flash).
                updateButtonDisplay();
            });
    t->start();
#endif
}

void UI_Constructor::updateTextWordCheckerDisplay() {
    if (!m_config.spellcheck()) {
        return;
    }

    JSCChecker::checkRange(ui->extFreeTextMsgEdit, 0, -1);
}

void UI_Constructor::updateTextStatsDisplay(QString text, int count) {
    // Use precise period in ms to avoid rounding error (3750ms → 4s loses accuracy)
    const double fpm = 60000.0 / JS8::Submode::periodMS(m_nSubMode);
    if (count > 0) {
        auto words = text.split(" ", Qt::SkipEmptyParts).length();
        auto wpm = QString::number(words / (count / fpm), 'f', 1);
        auto cpm = QString::number(text.length() / (count / fpm), 'f', 1);
        QString stats = QString("%1wpm / %2cpm").arg(wpm).arg(cpm);
#ifdef JS8_ENABLE_JTTY
        // [operator 2026-10-12] at JTTY speed the character count,
        // address included, beside the rate; 80 is the size of ONE
        // message. [audit L15, 2026-10-14] Counted from what goes on the
        // air, not estimated: in JS8 mode `text` is the JS8 builder's
        // rendering, which buildJttyFrames sends as it is; in JTTY mode
        // the box text goes as typed.
        if (m_nSubMode == Varicode::JS8CallJTTY) {
            int const onAir = jttyMode()
                ? ui->extFreeTextMsgEdit->toPlainText().simplified().length()
                : Varicode::rstrip(text).simplified().length();
            stats += QString(" / %1 chars (%2 per msg)")
                         .arg(onAir)
                         .arg(JTTY::MESSAGE_CHARS);
        }
#endif
        wpm_label.setText(stats);
        wpm_label.setVisible(true);
    } else {
        wpm_label.setVisible(false);
        wpm_label.clear();
    }
}

void UI_Constructor::updateTxButtonDisplay() {
    // can we transmit at all?
    bool canTransmit = ensureCanTransmit();
    // [BUILD 343.3 rxLock REVISION 2026-07-21] Third of the three
    // button-gate functions (guiUpdate + updateButtonDisplay are the
    // others). The RX-side lock must hold the Send button + Send-file
    // + Send-web-link during an active native RECEIVE too — otherwise
    // the operator keys a fresh TX mid-collect and stomps our own
    // ACKs. NOT folded into ensureCanTransmit(): that's the shared
    // monitor-TX gate the protocol's OWN ACK path relies on (ACKs
    // bypass this button via onChunkedWantToTransmit). Compose box
    // stays editable (arqBoxBusy, TX-only).
    // [autoroute] folded in: the operator's Send side locks during
    // auto-route (the executor's own TX rides the queue, not the
    // button); Halt stays live -- it is the cancel control.
    bool const arqRxBusy =
        (m_chunkedArq && m_chunkedArq->hasActiveRxWindow()) ||
        m_autoRouteActive;

    // if we're tuning or have a message queued
    if (m_tune || isMessageQueuedForTransmit()) {
        int count = m_txFrameCount;
        int left = m_txFrameQueue.count();
        int sent = count - left;
        QString buttonText;
        if (m_tune) {
            buttonText = State::Tuning.toString();
        } else if (m_transmitting || sent > 0) {
            // Elapsed-time countdown: total expected - wall-clock elapsed
            int totalExpected = count * m_TRperiod;
            int elapsed = m_txQueueStartTime.isValid()
                ? static_cast<int>(m_txQueueStartTime.secsTo(
                      DriftingDateTime::currentDateTimeUtc()))
                : 0;
            int secs = qMax(0, totalExpected - elapsed);
            qDebug("[TX-BTN] %s: left=%d count=%d sent=%d elapsed=%d total=%d secs=%d",
                   m_transmitting ? "SENDING" : "READY",
                   left, count, sent, elapsed, totalExpected, secs);
            buttonText = State::timed(
                m_transmitting ? State::Sending : State::Ready, secs);
        }
        ui->startTxButton->setText(buttonText);
        setSendSideEnabled(false);
        ui->startTxButton->setAutoRaise(true); // flat while queued
        // [FILE-XFER build 282] Chevron stays enabled full-time; the
        // menu action mirrors Send's disabled state (no TX while
        // queued / transmitting).
        if (m_sendFileAction) m_sendFileAction->setEnabled(false);
        syncIcs213ArqGate(); // [ICS213]
        if (m_sendWebLinkAction) m_sendWebLinkAction->setEnabled(false);
    } else {
        QString const buttonText =
            m_txFrameCountEstimate > 0
                ? State::timed(State::Send, m_txFrameCountEstimate * m_TRperiod)
                : State::Send.toString();
        ui->startTxButton->setText(buttonText);
        bool const sendEnabled = canTransmit && !arqRxBusy &&
                                 m_txFrameCountEstimate > 0 &&
                                 !ui->extFreeTextMsgEdit->toPlainText().isEmpty();
        setSendSideEnabled(sendEnabled);
        ui->startTxButton->setAutoRaise(false);
        // [FILE-XFER build 283] File send doesn't read the outgoing
        // widget, so the action's enable gate is just canTransmit —
        // an empty outgoing box is a valid starting state for "pick
        // a file to send". Chevron button itself stays enabled
        // full-time for discoverability.
        // [JTTY, operator 2026-10-12] file and web link ride chunked
        // data, which has no JTTY transport
        bool const jttySpeed = (m_nSubMode == Varicode::JS8CallJTTY);
        if (m_sendFileAction)
            m_sendFileAction->setEnabled(canTransmit && !arqRxBusy && !jttySpeed);
        syncIcs213ArqGate(); // [ICS213]
        if (m_sendWebLinkAction)
            m_sendWebLinkAction->setEnabled(canTransmit && !arqRxBusy && !jttySpeed);
    }
}

// [ICS213 2026-08-17] ONE authority for the ICS-213 ARQ gate: the
// "Send file" action's enabled state (operator: interlock applies
// "exactly when the ARQ other menu items are disabled"). Called
// after every site that sets m_sendFileAction, and when the form
// closes. Menu item additionally stays disabled while the form is
// OPEN (single instance, re-enables only when the form closes).
void UI_Constructor::syncIcs213ArqGate() {
    bool const busy = m_sendFileAction && !m_sendFileAction->isEnabled();
    // One form window at a time: the menu stays disabled while EITHER
    // the compose form or a reply form is open.
    if (m_sendIcs213Action)
        m_sendIcs213Action->setEnabled(!busy && !m_ics213Dialog &&
                                       !m_ics213ReplyDialog);
    if (m_ics213Dialog) m_ics213Dialog->setArqBusy(busy);
    if (m_ics213ReplyDialog) m_ics213ReplyDialog->setArqBusy(busy);
}

// [ICS213 reply] Open the received form in reply mode. Peer is the
// ORIGINAL SENDER (from the transfer), not the selected callsign —
// the reply goes back to whoever sent the form.
void UI_Constructor::openIcs213Reply(QString const &savedPath,
                                     QString const &fromCall) {
    // [#212 2026-09-28] Demoted with the other two. This function has
    // exactly ONE caller, the ARQ delivery hook, so it is always
    // unbidden: a form arrives and this opens by itself, possibly while
    // the operator is typing in another application. Announce, do not
    // grab. (An operator-invoked ICS-213 send is a different function
    // and still activates, correctly.)
    if (m_ics213ReplyDialog) {
        m_ics213ReplyDialog->raise();   // [#212] stacking only
        QApplication::alert(this, 0);
        return;
    }
    auto *dlg = new ICS213Dialog(
        m_settings, m_config.my_callsign(),
        QDir{FileTransfer::receiveDirectory()},
        [this](int const chars) {
            double const period =
                JS8::Submode::periodMS(m_nSubMode) / 1000.0;
            return (std::ceil(chars / 10.0) + 6.0) * period;
        },
        this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    if (!dlg->enterReplyMode(savedPath, fromCall)) {
        delete dlg; // warning already shown by enterReplyMode
        return;
    }
    m_ics213ReplyDialog = dlg;
    connect(dlg, &QObject::destroyed, this,
            [this]() { syncIcs213ArqGate(); });
    connect(dlg, &ICS213Dialog::sendRequested, this,
            [this, fromCall](QString const &path,
                             QString const &sparse) {
                startFileTransferViaArq(path, fromCall,
                                        /*requireLevel2=*/true, sparse);
            });
    syncIcs213ArqGate(); // menu off while open; seed busy state
    // [#212 2026-09-28] Unbidden: see the note at the top of this
    // function. Shown without activating, with an attention flash.
    dlg->setAttribute(Qt::WA_ShowWithoutActivating, true);
    dlg->show();
    dlg->raise();   // [#212] stacking only; activateWindow() is the thief
    QApplication::alert(this, 0);
}

QString UI_Constructor::callsignSelected(bool) {
    return m_selectedCallsign;
}


// --- Selection spec: central entry points ---

void UI_Constructor::selectCallsign(QString call, int submode) {
    if (call.isEmpty())
        return;
    scheduleSelectionRedraw(); // [audit M1(b)]

    // [TODO #84] Strip trailing punctuation from the selected
    // callsign. Clicking a message whose freetext begins with
    // "KN4WRX," would otherwise capture "KN4WRX," and send a
    // directed reply to that literal — invalid callsign on the
    // wire. Leading affixes like /P/M and '@' groups are preserved
    // (only trailing non-alphanumeric characters strip).
    while (!call.isEmpty()) {
        QChar const c = call.back();
        if (c.isLetterOrNumber() || c == QLatin1Char('/')) break;
        call.chop(1);
    }
    if (call.isEmpty())
        return;

    // Always switch mode even if same callsign (could be different row/mode)
    if (submode >= 0)
        autoSwitchMode(submode);

    // Pause HB when selecting a callsign (entering QSO)
    if (m_config.heartbeat_qso_pause()) {
        if (ui->hbMacroButton->isChecked()) {
            qWarning() << "[HAIL-DIAG] loop cancelled: callsign selected (QSO pause) call=" << call;
            ui->hbMacroButton->setChecked(false);
            m_hb_loop->onLoopCancel();
            m_hbPaused = true;
        }
        if (ui->cqMacroButton->isChecked()) {
            ui->cqMacroButton->setChecked(false);
            m_cq_loop->onLoopCancel();
        }
    }

#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-21: "setting Directed to is the only reason for
    // selecting a call"] JTTY mode: every selection -- any screen, any
    // route, the same call again too -- latches "Directed to". After the
    // selection has settled (next event-loop turn).
    QTimer::singleShot(0, this, [this]() { jttyAutoLatchDirected(); });
#endif

    if (call == m_selectedCallsign)
        return;

    m_selectedCallsign = call;

    if (!m_callSelectedTime.contains(call))
        m_callSelectedTime[call] = DriftingDateTime::currentDateTimeUtc();

    // Immediately select in callsign table if present
    ui->tableWidgetCalls->blockSignals(true);
    for (int r = 0; r < ui->tableWidgetCalls->rowCount(); ++r) {
        auto item = ui->tableWidgetCalls->item(r, 0);
        if (item && item->data(Qt::UserRole).toString() == call) {
            ui->tableWidgetCalls->selectRow(r);
            break;
        }
    }
    ui->tableWidgetCalls->blockSignals(false);

    // Clear stale callsign from outgoing box (placed by previous dbl-click on right panel)
    auto outText = ui->extFreeTextMsgEdit->toPlainText().trimmed().toUpper();
    if (!outText.isEmpty() && outText != call.toUpper()) {
        // Check if the outgoing box contains only a callsign from the callsign list
        for (auto const &key : m_callActivity.keys()) {
            if (key.toUpper() == outText) {
                ui->extFreeTextMsgEdit->clear();
                break;
            }
        }
    }

    refreshOutgoingPlaceholder();

    updateButtonDisplay();
    updateTextDisplay();
    statusChanged();
}

// [BUILD 341 arqPrompt] See header. Single writer so the ARQ-lock
// banner, the directed prompt, and the generic prompt can't fight:
// lock state wins; otherwise the prompt tracks the selection.
void UI_Constructor::refreshOutgoingPlaceholder() {
    if (!ui->extFreeTextMsgEdit) return;
    QString text;
    // [BUILD 355 oneban] THE single writer of the outgoing box's
    // placeholder. Precedence: live receive-session banner first —
    // onRxSessionChanged only sets m_rxBannerText and calls here, so
    // selection/negotiation/lock refreshes can no longer clobber the
    // banner mid-receive.
    if (m_autoRouteActive) {
        // [autoroute] Exactly this, nothing else (operator spec).
        // The main Halt button cancels the mode.
        text = QStringLiteral("Auto-route in progress...\n"
                              "Halt to cancel.");
    } else if (!m_rxBannerText.isEmpty()) {
        text = m_rxBannerText;
    } else if (m_chunkedArq && m_chunkedArq->isNegotiating()) {
        // [2026-07-23 negophase] The negotiation phase locks the same
        // controls as a transfer, so it needs its own wording — during
        // the QUERY ARQ? window no chunks exist yet and "MULTI-PART
        // MSG IN PROGRESS" would be a lie the operator can see.
        text = QStringLiteral("SETTING UP TRANSFER TO %1...")
                   .arg(m_chunkedArq->negotiatingPeer());
    } else if (m_arqBoxLocked) {
        text = QStringLiteral("MULTI-PART MSG IN PROGRESS...");
    } else if (QString const call = callsignSelected().trimmed();
               !call.isEmpty()) {
        text = QString("Type your outgoing directed message to %1 here.")
                   .arg(call).toUpper();
    } else {
        text = QString("Type your outgoing messages here.\n"
                       "Type partial call sign to search list.").toUpper();
    }
    if (ui->extFreeTextMsgEdit->placeholderText() != text) {
        ui->extFreeTextMsgEdit->setPlaceholderText(text);
    }
}

void UI_Constructor::clearSelection(bool keepBandRow) {
    scheduleSelectionRedraw(); // [audit M1(b)]
    // Restore HB if it was paused for this QSO (Build 122 set m_hbPaused
    // when entering selectCallsign() with heartbeat_qso_pause enabled).
    // The historical restore lived in callsignSelectedChanged(), but that
    // function was never called after Build 58 moved selection to explicit
    // click handlers — the timer was killed and never resumed. (J-IMP
    // build 215124da plumbs the restore through callsignSelectedChanged
    // from tableSelectionChanged; we inline it here instead since both
    // deselect paths funnel through clearSelection().)
    if (m_hbPaused) {
        ui->hbMacroButton->setChecked(true);
        m_hbPaused = false;
    }

    m_callSelectedTime.remove(m_selectedCallsign);
    m_selectedCallsign.clear();

    ui->tableWidgetRXAll->blockSignals(true);
    ui->tableWidgetCalls->blockSignals(true);
    if (!keepBandRow)
        ui->tableWidgetRXAll->clearSelection();
    ui->tableWidgetCalls->clearSelection();
    ui->tableWidgetRXAll->blockSignals(false);
    ui->tableWidgetCalls->blockSignals(false);

    // Clear stale callsign from outgoing box (no call selected now)
    auto outText = ui->extFreeTextMsgEdit->toPlainText().trimmed().toUpper();
    if (!outText.isEmpty()) {
        for (auto const &key : m_callActivity.keys()) {
            if (key.toUpper() == outText) {
                ui->extFreeTextMsgEdit->clear();
                break;
            }
        }
    }

    refreshOutgoingPlaceholder();

    updateButtonDisplay();
    updateTextDisplay();
    statusChanged();
}

// [clickspeed 2026-09-27, operator ruling] A click on a station sets
// THAT STATION'S speed. One fact, one authority: the clicked row
// already carries the speed that reaches the station, so nothing else
// needs to be remembered.
//
// This replaces a saved "previous standard speed" (m_prevStandardSubmode,
// deleted with this change). That variable was written in ONE place --
// the click that ENTERED Subspace -- and read on ANY click that left
// it, so every other route into Subspace (the mode buttons, the Mode
// menu, the API's MODE.SET_SPEED, the ARQ auto-switch) left the read
// with nothing matching it. Worse, it was initialised to
// Default::SUBMODE, and commit ea0447a4 (2026-04-08, "Default to
// Subspace mode on fresh install") changed that constant from Normal
// to Subspace -- so on a fresh session the "previous standard speed"
// WAS Subspace and the return click was a silent no-op. Its
// declaration still read `= 0  // saved standard mode`; the
// constructor's initialiser list overrode it.
// FIELD EVIDENCE (WM8Q, build 491, 2026-09-27): Subspace entered by
// hand for a V3 native transfer, transfer abandoned, Normal row
// clicked at 05:17:43Z to come back -- no-op, and nine ordinary
// messages then aired at Subspace to stations running Normal.
//
// Scope widened deliberately (operator ruling 2026-09-27): the rule
// now applies to EVERY speed pair, not just Subspace in and out. At
// Normal, clicking a Fast station used to do nothing at all and the
// reply went out at Normal, where that station could not hear it.
// Accepted cost: an exploratory click on a row of a different speed
// moves the operating speed, which reconfigures the decoder, the
// waterfall and the frame period.
//
// The TX guard below is unchanged: a click during a transmission, or
// with frames queued, still does not switch. setSubmode refuses in
// that state anyway, so the guard keeps the refusal out of the log.
// [dblclickspeed 2026-09-30, operator ruling] "Only a double-click on the
// callsign list and the band activity should change speed." The click
// paths that reach here are now EXACTLY two: on_tableWidgetCalls_
// cellDoubleClicked and on_tableWidgetRXAll_cellDoubleClicked. Single
// clicks, right-click menus (they route through the single-click
// handlers) and the centre-pane double-click select without touching
// the speed. selectCallsign()'s submode parameter is no longer passed by
// any caller; it stays so the API and monitor paths keep their signature.
// Protocol-driven switches (ARQ, auto-route, MODE.SET_SPEED) are not
// clicks and are unchanged.
void UI_Constructor::autoSwitchMode(int submode) {
    if (m_transmitting || m_txFrameCount > 0 || !m_txFrameQueue.isEmpty())
        return;  // don't switch mode during TX
    if (submode == m_nSubMode)
        return;
    setSubmode(submode);
}

void UI_Constructor::clearCallsignSelected() { clearSelection(); }

bool UI_Constructor::isRecentOffset(int submode, int offset) {
    if (abs(offset - freq()) <= JS8::Submode::rxThreshold(submode)) {
        return true;
    }
    return (m_rxRecentCache.contains(offset / 10 * 10) &&
            m_rxRecentCache[offset / 10 * 10]->secsTo(
                DriftingDateTime::currentDateTimeUtc()) < 120);
}

void UI_Constructor::markOffsetRecent(int offset) {
    m_rxRecentCache.insert(
        offset / 10 * 10, new QDateTime(DriftingDateTime::currentDateTimeUtc()),
        10);
    m_rxRecentCache.insert(
        offset / 10 * 10 + 10,
        new QDateTime(DriftingDateTime::currentDateTimeUtc()), 10);
}

bool UI_Constructor::isDirectedOffset(int offset, bool *pIsAllCall,
                                      CachedDirectedType const **pMark) {
    bool isDirected = (m_rxDirectedCache.contains(offset / 10 * 10) &&
                       m_rxDirectedCache[offset / 10 * 10]->date.secsTo(
                           DriftingDateTime::currentDateTimeUtc()) < 120);

    if (isDirected && pIsAllCall) {
        *pIsAllCall = m_rxDirectedCache[offset / 10 * 10]->isAllcall;
    }
    if (pMark)
        *pMark = isDirected ? m_rxDirectedCache[offset / 10 * 10] : nullptr;

    return isDirected;
}

// [operator 2026-10-19] ONE rule for "this band-activity row is red": the
// row builder and the once-a-second age pass both ask here. A JS8 mark
// colours its 10 Hz neighbourhood (as ever); a JTTY mark carries the
// station and offset it came from and colours only that station's row
// (list by call) or that line (list by offset) -- a neighbour 5 Hz away
// is not addressing me. *pStation: a JTTY mark (the red then wins over
// the CQ and highlight-word colours; the selection still covers it).
bool UI_Constructor::rowDirectedToMe(QString const &rowCall, int rowOffset,
                                     bool *pStation) {
    bool allCall = false;
    CachedDirectedType const *mark = nullptr;
    if (pStation) *pStation = false;
    if (!isDirectedOffset(rowOffset, &allCall, &mark) || allCall || !mark)
        return false;
    // JS8: the 10 Hz neighbourhood (a JS8 row drifts a few Hz). [operator
    // 2026-11-08, K7RIE + W0IFM both at 2405, only W0IFM addressed me]
    // Listed by callsign, two stations in one bucket are two rows: only
    // the sender's row turns red.
    if (mark->offset < 0)
        return !bandListByCall() || mark->call.isEmpty() || rowCall == mark->call;
    // JTTY, listed by offset: the line. Listed by callsign: the sender's
    // row; a mark without a call, the unattributed row at its line.
    // [operator 2026-10-20, KI7URZ 1603] An unattributed row (no call) was
    // taken for an offset-mode row and matched a station's mark by Hz.
    bool const match =
        !bandListByCall() ? rowOffset == mark->offset
        : !mark->call.isEmpty() ? rowCall == mark->call
                                : rowCall.isEmpty() && rowOffset == mark->offset;
    if (match && pStation) *pStation = true;
    return match;
}

void UI_Constructor::markOffsetDirected(int offset, bool isAllCall,
                                        QString const *station, bool exact) {
    QDateTime const now = DriftingDateTime::currentDateTimeUtc();
    // a station given (JTTY, possibly an empty call) = exact; none, or a
    // JS8 sender (exact false) = the 10 Hz neighbourhood
    QString const call = station ? *station : QString();
    int const markOffset = station && exact ? offset : -1;
    m_rxDirectedCache.insert(offset / 10 * 10,
                             new CachedDirectedType{isAllCall, now, call, markOffset}, 10);
    m_rxDirectedCache.insert(offset / 10 * 10 + 10,
                             new CachedDirectedType{isAllCall, now, call, markOffset}, 10);
    // [operator 2026-10-19] the "my call" red: when it is set, painted
    // ([DIRMARK] paint, displayBandActivity) and cleared, and by whom
    qWarning() << "[DIRMARK] set" << offset / 10 * 10 << "allcall=" << isAllCall
               << "station=" << call << "offset" << offset;
}

void UI_Constructor::clearOffsetDirected(int offset, char const *why) {
    if (m_rxDirectedCache.contains(offset / 10 * 10) ||
        m_rxDirectedCache.contains(offset / 10 * 10 + 10))
        qWarning() << "[DIRMARK] cleared" << offset / 10 * 10 << "by" << why;
    m_rxDirectedCache.remove(offset / 10 * 10);
    m_rxDirectedCache.remove(offset / 10 * 10 + 10);
}

bool UI_Constructor::isMyCallIncluded(const QString &text) {
    QString myCall = Radio::base_callsign(m_config.my_callsign());

    if (myCall.isEmpty()) {
        return false;
    }

    if (!text.contains(myCall)) {
        return false;
    }

    auto calls = Varicode::parseCallsigns(text);
    return calls.contains(myCall) || calls.contains(m_config.my_callsign());
}

bool UI_Constructor::isAllCallIncluded(const QString &text) {
    return text.contains("@ALLCALL") || text.contains("@HB");
}

// [ackquiet #222 / ss701] See the header. Deliberately the SAME three
// literals the SuperSpotter detector has keyed on since Build 474 --
// we already carry the risk of @MAGNET changing this wire shape, and
// carrying it in one place is the whole point.
bool UI_Constructor::isMagnetFormText(QString const &text) {
    return text.contains(QLatin1String("F!701A")) ||
           text.contains(QLatin1String("F!701B")) ||
           text.contains(QLatin1String("F!701C"));
}

// [#222, operator 2026-09-14] A pull is SuperSpotter's Expect request
// for ANY MCForm: "E? F!<code>" (relayed: "E? F!<code> *DE* ORIGIN").
// A submission carries the form code without "E?" and gets its ACK.
bool UI_Constructor::isFormPull(QString const &text) {
    static QRegularExpression const re(
        QStringLiteral("\\bE\\?\\s+F![A-Z0-9]+"));
    return re.match(text).hasMatch();
}

bool UI_Constructor::isGroupCallIncluded(const QString &text) {
    return m_config.my_groups().contains(text);
}

void UI_Constructor::processActivity(bool force) {
    if (!m_rxDirty && !force) {
        return;
    }

    // Recent Rx Activity
    processRxActivity();

    // Process Idle Activity
    processIdleActivity();

    // Grouped Compound Activity
    processCompoundActivity();

    // Buffered Activity
    processBufferedActivity();

    // Command Activity
    processCommandActivity();

    // Process PSKReporter Spots
    processSpots();

    m_rxDirty = false;
}


void UI_Constructor::setDrift(int n) { DriftingDateTime::setDrift(n); }

void UI_Constructor::matchCallsignFromInput() {
    QString text = ui->extFreeTextMsgEdit->toPlainText().trimmed();

    // Only match a single word (no spaces)
    if (text.contains(' ')) return;

    // Ignore @ directives (@ALLCALL, @HB, etc.)
    if (text.startsWith('@')) return;

    // Clear previous type-ahead highlight
    for (int r = 0; r < ui->tableWidgetCalls->rowCount(); ++r) {
        for (int c = 0; c < ui->tableWidgetCalls->columnCount(); ++c) {
            auto item = ui->tableWidgetCalls->item(r, c);
            if (item && item->data(Qt::UserRole + 1).toBool()) {
                item->setBackground(QBrush());
                item->setData(Qt::UserRole + 1, false);
            }
        }
    }

    if (text.length() < 2) return;

    // Search callsign table for matching row — highlight and scroll
    for (int r = 0; r < ui->tableWidgetCalls->rowCount(); ++r) {
        auto item = ui->tableWidgetCalls->item(r, 1);  // column 1 = callsign
        if (item) {
            QString call = item->data(Qt::UserRole).toString();
            if (call.startsWith(text, Qt::CaseInsensitive)) {
                // Subtle gray highlight on the matching row
                QColor highlight(0, 0, 0, 20);  // very subtle
                for (int c = 0; c < ui->tableWidgetCalls->columnCount(); ++c) {
                    auto cell = ui->tableWidgetCalls->item(r, c);
                    if (cell) {
                        cell->setBackground(highlight);
                        cell->setData(Qt::UserRole + 1, true);  // mark for clearing
                    }
                }
                ui->tableWidgetCalls->scrollToItem(item);
                return;
            }
        }
    }
}

void UI_Constructor::processIdleActivity() {
    // Don't insert MFI markers for our own outgoing frames during TX
    if (m_transmitting)
        return;

    auto const now = DriftingDateTime::currentDateTimeUtc();

    // if we detect an idle offset, insert an ellipsis into the activity queue
    // and band activity

    for (auto [offset, activity] : m_bandActivity.asKeyValueRange()) {
        if (activity.isEmpty())
            continue;

        auto const last = activity.last();

        if ((last.bits & Varicode::JS8CallLast) == Varicode::JS8CallLast)
            continue;
        if (last.text == m_config.mfi())
            continue;
        if (last.utcTimestamp.msecsTo(now) <
            JS8::Submode::periodMS(last.submode) * 2)
            continue;

        ActivityDetail d = {};
        d.text = m_config.mfi();
        d.utcTimestamp = last.utcTimestamp;
        d.snr = last.snr;
        d.tdrift = last.tdrift;
        d.dial = last.dial;
        d.offset = last.offset;
        d.submode = last.submode;

        if (hasExistingMessageBuffer(d.submode, offset, false, nullptr)) {
            m_messageBuffer[offset].msgs.append(d);
        }

        m_rxActivityQueue.append(d);
        activity.append(d);
    }
}

void processRxActivity(); // JS8_Mainwindow/processRxActivity.cpp

// [BUILD 358 cppos] See header. On the air a compound callsign frame
// IMMEDIATELY precedes the frame that references it, so ring position
// orders every pair unambiguously — arrival order does not (async
// decode passes deliver out of order; third confirmed consumer of the
// revoked ordering guarantee, see reference_async_order_consumers).
int UI_Constructor::compoundIndexBefore(QQueue<CallDetail> const &comp,
                                        qint64 const consumerAbsPos) const {
    if (consumerAbsPos <= 0)
        return -1;
    constexpr qint64 kMaxGapSamples = 3LL * 30240; // 3 frame-lengths
    int best = -1;
    qint64 bestPos = -1;
    for (int i = 0; i < comp.size(); ++i) {
        qint64 const p = comp.at(i).absPos;
        if (p <= 0 || p >= consumerAbsPos)
            continue;
        if (consumerAbsPos - p > kMaxGapSamples)
            continue;
        if (p > bestPos) {
            bestPos = p;
            best = i;
        }
    }
    return best;
}

void UI_Constructor::processCompoundActivity() {
    if (m_messageBuffer.isEmpty()) {
        return;
    }

    // group compound callsign and directed commands together.
    foreach (auto freq, m_messageBuffer.keys()) {

        auto &buffer = m_messageBuffer[freq];

        qCDebug(mainwindow_js8) << "-> grouping buffer for freq" << freq;

        if (buffer.compound.isEmpty()) {
            qCDebug(mainwindow_js8) << "-> buffer.compound is empty...skip";
            continue;
        }

        // if we don't have an initialized command, skip...
        int bits = buffer.cmd.bits;
        bool validBits =
            (bits == Varicode::JS8Call ||
             ((bits & Varicode::JS8CallFirst) == Varicode::JS8CallFirst) ||
             ((bits & Varicode::JS8CallLast) == Varicode::JS8CallLast) ||
             ((bits & Varicode::JS8CallData) == Varicode::JS8CallData));
        if (!validBits) {
            qCDebug(mainwindow_js8) << "-> buffer.cmd bits is invalid...skip";
            continue;
        }

        // if we need two compound calls, but less than two have arrived...skip
        if (buffer.cmd.from == "<....>" && buffer.cmd.to == "<....>" &&
            buffer.compound.length() < 2) {
            qCDebug(mainwindow_js8)
                << "-> buffer needs two compound, but has less...skip";
            continue;
        }

        // if we need one compound call, but non have arrived...skip
        if ((buffer.cmd.from == "<....>" || buffer.cmd.to == "<....>") &&
            buffer.compound.length() < 1) {
            qCDebug(mainwindow_js8)
                << "-> buffer needs one compound, but has less...skip";
            continue;
        }

        // [BUILD 358 cppos] Position-mode resolution: match each
        // placeholder to the compound entry that ON-AIR immediately
        // precedes its consumer (from-compound airs before
        // to-compound airs before the directed frame, so with both
        // needed: to = closest below the cmd's position, from =
        // closest below the to-entry's). Arrival-order dequeue
        // remains ONLY for standard-decoder events (absPos == 0),
        // where delivery order IS on-air order. If position mode
        // can't find a companion yet (async inversion delivered it
        // late), SKIP this pass — the buffer persists and the pair
        // resolves when the late frame lands, instead of mis-gluing.
        bool const posMode = buffer.cmd.absPos > 0;
        auto const applyCompound = [&buffer](CallDetail const &d,
                                             bool const isFrom) {
            if (isFrom) {
                buffer.cmd.from = d.call;
                buffer.cmd.grid = d.grid;
            } else {
                buffer.cmd.to = d.call;
            }
            buffer.cmd.isCompound = true;
            buffer.cmd.utcTimestamp =
                qMin(buffer.cmd.utcTimestamp, d.utcTimestamp);
            if ((d.bits & Varicode::JS8CallLast) == Varicode::JS8CallLast) {
                buffer.cmd.bits = d.bits;
            }
        };
        if (posMode) {
            bool const needFrom = buffer.cmd.from == "<....>";
            bool const needTo = buffer.cmd.to == "<....>";
            if (needFrom || needTo) {
                int idxFrom = -1, idxTo = -1;
                if (needFrom && needTo) {
                    idxTo = compoundIndexBefore(buffer.compound,
                                                buffer.cmd.absPos);
                    if (idxTo >= 0)
                        idxFrom = compoundIndexBefore(
                            buffer.compound,
                            buffer.compound.at(idxTo).absPos);
                    if (idxFrom < 0)
                        idxTo = -1; // need the pair or nothing
                } else if (needFrom) {
                    idxFrom = compoundIndexBefore(buffer.compound,
                                                  buffer.cmd.absPos);
                } else {
                    idxTo = compoundIndexBefore(buffer.compound,
                                                buffer.cmd.absPos);
                }
                if ((needFrom && idxFrom < 0) || (needTo && idxTo < 0)) {
                    qCDebug(mainwindow_js8)
                        << "-> cppos: companion frame not in buffer "
                           "yet (positions)...waiting";
                    continue;
                }
                if (idxFrom >= 0)
                    applyCompound(buffer.compound.at(idxFrom), true);
                if (idxTo >= 0)
                    applyCompound(buffer.compound.at(idxTo), false);
                // Remove claimed entries, higher index first.
                for (int idx : {qMax(idxFrom, idxTo),
                                qMin(idxFrom, idxTo)}) {
                    if (idx >= 0)
                        buffer.compound.removeAt(idx);
                }
            }
        } else {
            if (buffer.cmd.from == "<....>") {
                applyCompound(buffer.compound.dequeue(), true);
            }
            if (buffer.cmd.to == "<....>") {
                applyCompound(buffer.compound.dequeue(), false);
            }
        }

        if ((buffer.cmd.bits & Varicode::JS8CallLast) !=
            Varicode::JS8CallLast) {
            qCDebug(mainwindow_js8) << "-> still not last message...skip";
            continue;
        }

        // fixup the datetime with the "minimum" dt seen
        // this will allow us to delete the activity lines
        // when the compound buffered command comes in.
        auto dt = buffer.cmd.utcTimestamp;
        foreach (auto c, buffer.compound) {
            dt = qMin(dt, c.utcTimestamp);
        }
        foreach (auto m, buffer.msgs) {
            dt = qMin(dt, m.utcTimestamp);
        }
        buffer.cmd.utcTimestamp = dt;

        qCDebug(mainwindow_js8)
            << "buffered compound command ready" << buffer.cmd.from
            << buffer.cmd.to << buffer.cmd.cmd;

        // [oneprefix #176, 2026-09-06] Mark the flushed command as
        // buffered, exactly as processBufferedActivity does. This
        // flush path left the flag false, so the overheard-on-offset
        // display gate ("!d.isBuffered") re-printed the assembled
        // line ON TOP of the typeahead that already painted it --
        // the "whole line twice, identical timestamp+offset" symptom
        // (WD4KAV 2026-08-24 04:59Z capture).
        buffer.cmd.isBuffered = true;
        m_rxCommandQueue.append(buffer.cmd);
        m_messageBuffer.remove(freq);

        // TODO: only if to me?
        m_lastClosedMessageBufferOffset = freq;
    }
}

void processBufferedActivity(); // JS8_Mainwindow/processBufferedActivity.cpp

void processCommandActivity(); // JS8_Mainwindow/processCommandActivity.cpp

QString UI_Constructor::inboxPath() {
    return QDir::toNativeSeparators(
        m_config.writeable_data_dir().absoluteFilePath("inbox.db3"));
}

void UI_Constructor::refreshInboxCounts() {
    auto inbox = Inbox(inboxPath());
    if (inbox.open()) {
        // reset inbox counts
        m_rxInboxCountCache.clear();

        // compute new counts from db
        auto v = inbox.values("UNREAD", "$", "%", 0, 10000);
        foreach (auto pair, v) {
            auto params = pair.second.params();
            auto to = params.value("TO").toString();
            if (to.isEmpty() || to != m_config.my_callsign()) {
                continue;
            }
            auto from = params.value("FROM").toString();
            if (from.isEmpty()) {
                continue;
            }

            m_rxInboxCountCache[from] = m_rxInboxCountCache.value(from, 0) + 1;

            if (!m_callActivity.contains(from)) {
                auto const utc = params.value("UTC").toString();
                auto const snr = params.value("SNR").toInt();
                auto const dial = params.value("DIAL").toInt();
                auto const offset = params.value("OFFSET").toInt();
                auto const tdrift = params.value("TDRIFT").toInt();
                auto const submode = params.value("SUBMODE").toInt();

                CallDetail cd;
                cd.call = from;
                cd.snr = snr;
                cd.dial = dial;
                cd.offset = offset;
                cd.tdrift = tdrift;
                cd.utcTimestamp = QDateTime(
                    QDate::fromString(utc.left(10), "yyyy-MM-dd"),
                    QTime::fromString(utc.mid(11), "hh:mm:ss"),
                    QTimeZone::utc());
                cd.ackTimestamp = cd.utcTimestamp;
                cd.submode = submode;
                logCallActivity(cd, false);
            }
        }

        // Now handle group message counts
        QMap<QString, int> groupMessageCounts = inbox.getGroupMessageCounts();
        foreach (auto key, groupMessageCounts.keys()) {
            m_rxInboxCountCache[key] = groupMessageCounts[key];
        }
    }
}

bool UI_Constructor::hasMessageHistory(QString call) {
    auto inbox = Inbox(inboxPath());
    if (!inbox.open()) {
        return false;
    }

    int store = inbox.count("STORE", "$.params.TO", call);
    int unread = inbox.count("UNREAD", "$.params.FROM", call);
    int read = inbox.count("READ", "$.params.FROM", call);
    return (store + unread + read) > 0;
}

int UI_Constructor::addCommandToMyInbox(CommandDetail d) {
    // local cache for inbox count
    m_rxInboxCountCache[d.from] = m_rxInboxCountCache.value(d.from, 0) + 1;

    // add it to my unread inbox
    return addCommandToStorage("UNREAD", d);
}

int UI_Constructor::addCommandToStorage(QString type, CommandDetail d) {
    // inbox:
    auto inbox = Inbox(inboxPath());
    if (!inbox.open()) {
        return -1;
    }

    QVariantMap v = {
        {"UTC", QVariant(d.utcTimestamp.toString("yyyy-MM-dd hh:mm:ss"))},
        {"TO", QVariant(d.to)},
        {"FROM", QVariant(d.from)},
        {"PATH", QVariant(d.relayPath)},
        {"TDRIFT", QVariant(d.tdrift)},
        {"FREQ", QVariant(d.dial + d.offset)},
        {"DIAL", QVariant(d.dial)},
        {"OFFSET", QVariant(d.offset)},
        {"CMD", QVariant(d.cmd)},
        {"SNR", QVariant(d.snr)},
        {"SUBMODE", QVariant(d.submode)},
    };

    if (!d.grid.isEmpty()) {
        v["GRID"] = QVariant(d.grid);
    }

    if (!d.extra.isEmpty()) {
        v["EXTRA"] = QVariant(d.extra);
    }

    if (!d.text.isEmpty()) {
        v["TEXT"] = QVariant(d.text);
    }

    auto m = Message(type, "", v);

    int msgId = inbox.append(m);

    emit messageAdded(msgId);

    return msgId;
}

int UI_Constructor::getNextMessageIdForCallsign(QString callsign) {
    auto inbox = Inbox(inboxPath());
    if (!inbox.open()) {
        return -1;
    }

    auto v1 = inbox.values("STORE", "$.params.TO", callsign, 0, 10);
    foreach (auto pair, v1) {
        auto params = pair.second.params();
        auto text = params.value("TEXT").toString().trimmed();
        if (!text.isEmpty()) {
            return pair.first;
        }
    }

    auto v2 = inbox.values("STORE", "$.params.TO",
                           Radio::base_callsign(callsign), 0, 10);
    foreach (auto pair, v2) {
        auto params = pair.second.params();
        auto text = params.value("TEXT").toString().trimmed();
        if (!text.isEmpty()) {
            return pair.first;
        }
    }

    return -1;
}

int UI_Constructor::getLookaheadMessageIdForCallsign(QString callsign,
                                                     int msgId) {
    auto inbox = Inbox(inboxPath());
    if (!inbox.open()) {
        return -1;
    }

    int mid = inbox.getLookaheadMessageIdForCallsign(callsign, msgId);

    if (mid == -1) {
        mid = inbox.getLookaheadMessageIdForCallsign(
            Radio::base_callsign(callsign), msgId);
    }

    if (mid != -1) {
        return mid;
    }

    return -1;
}

// Facade for Inbox::getNextGroupMessageIdForCallsign
int UI_Constructor::getNextGroupMessageIdForCallsign(QString group_name,
                                                     QString callsign) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return -1;
    }

    return inbox.getNextGroupMessageIdForCallsign(group_name, callsign);
}

// Facade for Inbox::getLookaheadGroupMessageIdForCallsign
int UI_Constructor::getLookaheadGroupMessageIdForCallsign(QString group_name,
                                                          QString callsign,
                                                          int afterMsgId) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return -1;
    }

    int mid = inbox.getLookaheadGroupMessageIdForCallsign(group_name, callsign,
                                                          afterMsgId);

    if (mid == -1) {
        mid = inbox.getLookaheadGroupMessageIdForCallsign(
            group_name, Radio::base_callsign(callsign), afterMsgId);
    }

    if (mid != -1) {
        return mid;
    }

    return -1;
}

// Facade for Inbox::countUnreadForCallsign
int UI_Constructor::countUnreadForCallsign(const QString &callsign) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return 0;
    }

    return inbox.countUnreadForCallsign(callsign);
}

// Facade for Inbox::countGroupUnreadForCallsign
int UI_Constructor::countGroupUnreadForCallsign(const QString &group_name,
                                            const QString &callsign) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return 0;
    }

    return inbox.countGroupUnreadForCallsign(group_name, callsign);
}

// Facade for Inbox::markGroupMsgDeliveredForCallsign
bool UI_Constructor::markGroupMsgDeliveredForCallsign(int msgId,
                                                      QString callsign) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return false;
    }

    return inbox.markGroupMsgDeliveredForCallsign(msgId, callsign);
}

bool UI_Constructor::markMsgDelivered(int mid, Message msg) {
    Inbox inbox(inboxPath());
    if (!inbox.open()) {
        return false;
    }

    msg.setType("DELIVERED");
    return inbox.set(mid, msg);
}

QStringList UI_Constructor::parseRelayPathCallsigns(QString from,
                                                    QString text) {
    QStringList calls;
    QString callDePattern = {
        R"(\s([*]DE[*]|VIA)\s(?<callsign>\b(?<prefix>[A-Z0-9]{1,4}\/)?(?<base>([0-9A-Z])?([0-9A-Z])([0-9])([A-Z])?([A-Z])?([A-Z])?)(?<suffix>\/[A-Z0-9]{1,4})?)\b)"};
    QRegularExpression re(callDePattern);
    auto iter = re.globalMatch(text);
    while (iter.hasNext()) {
        auto match = iter.next();
        calls.prepend(match.captured("callsign"));
    }
    calls.prepend(from);
    return calls;
}

void UI_Constructor::processSpots() {
    if (!m_config.spot_to_reporting_networks()) {
        m_rxCallQueue.clear();
        return;
    }

    if (m_rxCallQueue.isEmpty()) {
        return;
    }

    // Is it ok to post spots to PSKReporter?
    int nsec = DriftingDateTime::currentSecsSinceEpoch() - m_secBandChanged;
    bool okToPost = (nsec > (4 * m_TRperiod) / 5);
    if (!okToPost) {
        return;
    }

    while (!m_rxCallQueue.isEmpty()) {
        CallDetail d = m_rxCallQueue.dequeue();
        if (d.call.isEmpty()) {
            continue;
        }

        if (m_config.spot_blacklist().contains(d.call) ||
            m_config.spot_blacklist().contains(Radio::base_callsign(d.call))) {
            continue;
        }

        qCDebug(mainwindow_js8) << "spotting call to reporting networks"
                                << d.call << d.snr << d.dial << d.offset;

        spotReport(d.submode, d.dial, d.offset, d.snr, d.call, d.grid);
        pskLogReport("JS8", d.dial, d.offset, d.snr, d.call, d.grid,
                     d.utcTimestamp);

        if (canSendNetworkMessage()) {
            sendNetworkMessage("RX.SPOT", "",
                               {
                                   {"_ID", QVariant(-1)},
                                   {"FREQ", QVariant(d.dial + d.offset)},
                                   {"DIAL", QVariant(d.dial)},
                                   {"OFFSET", QVariant(d.offset)},
                                   {"CALL", QVariant(d.call)},
                                   {"SNR", QVariant(d.snr)},
                                   {"GRID", QVariant(d.grid)},
                               });
        }
    }
}

/**
 * @brief Processes the outgoing message queue and initiates transmission.
 *
 * This function is called periodically (once per second) to check if there
 * are pending messages in m_txMessageQueue that can be transmitted. It
 * implements several guard conditions to ensure safe transmission:
 *
 * - The frame queue (m_txFrameQueue) must be empty
 * - The message text box must be empty
 * - No active transmission in progress (m_transmitting and m_txFrameCount)
 * - Low priority messages must wait 30 seconds after last transmission
 *
 * When conditions are met, the next message is dequeued, placed in the
 * message text box, and transmission is initiated for high-priority messages.
 *
 * @note This function works in conjunction with resetMessageTransmitQueue()
 *       to support queuing multiple messages (e.g., APRS relay messages)
 *       that are transmitted sequentially.
 */
void UI_Constructor::processTxQueue() {
#if IDLE_BLOCKS_TX
    if (m_tx_watchdog) {
        return;
    }
#endif

    if (m_txMessageQueue.isEmpty()) {
        return;
    }

    // [arqhold, operator 2026-08-31: "hold-while-session-active"]
    // A queued message draining between ARQ chunks keys into the
    // ACK-listening window and stomps the session. Hold the WHOLE
    // drain while chunks are in flight (either direction). The
    // backlog drains after the session -- deliberately
    // hold-not-clear (the operator can type during ARQ, so queued
    // items have legitimacy auto-route's do not).
    // [negodrain 2026-09-03] Gate on CHUNK SENDS, not the full
    // hasActiveTxSession(): the negotiation phase's own capability
    // QUERY rides this queue, and the broader predicate starved it
    // (WM8Q/P file-send deadlock -- "the session cannot starve
    // itself" was wrong, the preflight query was the missed queue
    // user).
    // [modegate 2026-09-04, special-case enumeration item 4] The
    // RECEIVE side now uses hasActiveRxTransfer -- this gate's own
    // comment always said "either direction", but the V3-only
    // hasActiveRxWindow let queued messages drain between a V1/V2
    // receive's ACK keyups, exactly the stomping the gate was built
    // against. Aligns with the reply-gate's predicate.
    if (m_chunkedArq && (m_chunkedArq->hasActiveChunkSends() ||
                         m_chunkedArq->hasActiveRxTransfer())) {
        return;
    }

    // grab the next message...
    auto head = m_txMessageQueue.head();

    // decide if it's ok to transmit...
    int f = head.offset;
    if (f == -1) {
        f = freq();
    }

    // we need a valid frequency...
    if (f <= 0) {
        return;
    }

    // tx frame queue needs to be empty...
    if (!m_txFrameQueue.isEmpty()) {
        return;
    }

    // our message box needs to be empty...
    // [TODO #331, field 2026-10-30] ...or hold only a parked auto-reply
    // (AUTO off parked "KF0SOY SNR +09" at 19:01; it blocked every
    // later reply for 40 min and was sent stale by hand). A parked
    // reply is replaced by the next one: addMessageText(clear) below.
    if (!ui->extFreeTextMsgEdit->toPlainText().isEmpty()) {
        if (!boxHoldsParkedAutoReply()) {
            return;
        }
        qCWarning(mainwindow_js8)
            << "[TX-QUEUE] parked auto-reply replaced:"
            << m_lastQueueInjectedText.left(40)
            << "->" << head.message.left(40);
    }

    // don't process if we're currently transmitting...
    if (isMessageQueuedForTransmit()) {
        return;
    }

    // and if we are a low priority message, we need to have not transmitted
    // in the past 30 seconds...
    if (head.priority <= PriorityLow &&
        m_lastTxStartTime.secsTo(DriftingDateTime::currentDateTimeUtc()) <=
            30) {
        return;
    }

    // if so... dequeue the next message from the queue...
    auto message = m_txMessageQueue.dequeue();

    // add the message to the outgoing message text box
    addMessageText(message.message, true);

    // [QUEUE PROVENANCE 2026-06-10 build 247] Snapshot the post-inject
    // edit-box content so startTx can detect a queue-injected manual
    // send and route to startTxNonArq (no ARQ wrapping). Without this,
    // PriorityNormal autoreplies with autoreply OFF sit in the box
    // until the operator clicks Send — and that click hits the ARQ
    // gate, which mis-classifies relay-marker reply paths
    // (e.g. "K9AVT>WM8Q STATUS …") as explicit ARQ-relay requests and
    // wraps them. Snapshot the actual edit-box content (not
    // message.message) because addMessageText may have prefixed a
    // space or otherwise normalized the text.
    m_lastQueueInjectedText = ui->extFreeTextMsgEdit->toPlainText();
    m_lastQueueInjectedAutoReply = message.autoReply;

    // check to see if this is a high priority message, or if we have
    // autoreply enabled, or if this is a ping and the ping button is
    // enabled
    bool isHB = message.message.contains(" HEARTBEAT ") ||
                message.message.contains(" HB ");
    if (message.priority >= PriorityHigh || isHB ||
        ui->actionModeAutoreply->isChecked()) {
        // then try to set the frequency...
        setFreqOffsetForRestore(f, true);

        // Then prepare to transmit. CRUCIAL: bypass toggleTx(true) so we
        // don't route through on_startTxButton_toggled → startTx → ARQ
        // gate. Auto-replies / queue-drained traffic (autoreply, HB/CQ
        // loops, TCP API, relay) must NEVER get ARQ-wrapped no matter
        // what mode is enabled — that wrapping is reserved for messages
        // the operator places in the outgoing box and Sends manually.
        // The button visual still flips to "checked" so the UI matches
        // the in-flight state; QSignalBlocker prevents the toggle slot
        // (which would call startTx and re-enter the ARQ gate) from
        // firing.
        {
            QSignalBlocker const block(ui->startTxButton);
            ui->startTxButton->setChecked(true);
        }
        startTxNonArq();
    }

    if (message.callback) {
        message.callback();
    }
}

void UI_Constructor::displayActivity(bool force) {
    // [#298, 2026-10-14] A rebuild when the band activity's CONTENT
    // changed (the signature moved since displayBandActivity last
    // stored it), when the age pass asked for one, or when a caller
    // forces it. The GUI tick no longer forces: at a 2 s period
    // (Subspace, JTTY) that force was true every second and the table
    // was rebuilt under every double-click.
    bool const changed = bandActivitySignature() != m_bandActivitySignature;
    if (!m_rxDisplayDirty && !changed && !force) {
        return;
    }

    // Band Activity
    displayBandActivity();

    // Call Activity
    displayCallActivity();

    m_rxDisplayDirty = false;
}

quint64 UI_Constructor::bandActivitySignature() const {
    quint64 sig = 1469598103934665603ULL; // FNV-1a, folded per field
    auto const mix = [&sig](quint64 v) {
        sig ^= v;
        sig *= 1099511628211ULL;
    };
    auto const fold = [&](BandActivity const &map) {
        for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
            mix(static_cast<quint64>(it.key()));
            mix(static_cast<quint64>(it.value().size()));
            for (auto const &d : it.value()) {
                mix(static_cast<quint64>(d.utcTimestamp.toMSecsSinceEpoch()));
                mix(static_cast<quint64>(d.text.size()));
                mix(static_cast<quint64>(d.bits));
            }
        }
    };
    fold(m_bandActivity);
    // [audit M1(d)] callsign mode attributes a sender-less piece to the
    // station last heard nearest it: a change in the station list is a
    // change in what the band activity shows
    mix(static_cast<quint64>(m_callActivityVersion));
#ifdef JS8_ENABLE_JTTY
    fold(m_jttyActivity);
#endif
    return sig;
}

void UI_Constructor::scheduleSelectionRedraw() {
    if (m_selectionRedrawPending) return; // one redraw per burst of clicks
    m_selectionRedrawPending = true;
    QTimer::singleShot(QApplication::doubleClickInterval() + 50, this,
                       [this]() {
                           m_selectionRedrawPending = false;
                           displayActivity(true);
                       });
}

// [#298] The once-per-second pass over the EXISTING rows: rewrite the
// Age cells in place (the call list's Build 121 treatment), and ask
// for a rebuild only when a row crossed the aging limit since it was
// built, or when its directed tint no longer matches the marker.
void UI_Constructor::refreshBandActivityAgeOnly() {
    auto *table = ui->tableWidgetRXAll;
    QDateTime const now = DriftingDateTime::currentDateTimeUtc();
    int const aging = m_config.activity_aging();
    for (int r = 0; r < table->rowCount(); ++r) {
        auto *ageItem = table->item(r, BAAge);
        if (!ageItem) continue;
        QDateTime const ts = ageItem->data(Qt::UserRole).toDateTime();
        if (ts.isValid()) {
            ageItem->setText(since(ts));
            bool const agedNow = aging && ts.secsTo(now) / 60 >= aging;
            if (agedNow && !ageItem->data(Qt::UserRole + 2).toBool())
                m_rxDisplayDirty = true;
        }
        // [audit M1(c)] an older piece of the row crossing the limit
        QDateTime const oldest = ageItem->data(Qt::UserRole + 3).toDateTime();
        if (aging && oldest.isValid() && oldest.secsTo(now) / 60 >= aging &&
            !ageItem->data(Qt::UserRole + 4).toBool())
            m_rxDisplayDirty = true;
        if (auto *offsetItem = table->item(r, BAOffset)) {
            auto *callItem = table->item(r, BACallsign);
            bool const tintNow = rowDirectedToMe(
                callItem ? callItem->data(Qt::UserRole).toString() : QString(),
                offsetItem->data(Qt::UserRole).toInt());
            if (tintNow != ageItem->data(Qt::UserRole + 1).toBool())
                m_rxDisplayDirty = true;
        }
    }
}

// updateBandActivity
void displayBandActivity(); // JS8_Mainwindow/displayBandActivity.cpp

// updateCallActivity
void displayCallActivity(); // JS8_Mainwindow/displayCallActivity.cpp

void UI_Constructor::emitPTT(bool on) {
    // [pttlog 2026-10-27] THE moment PTT is commanded, on the GUI
    // thread, at every speed, always in the diag log. The rig thread
    // logs its own "[PTT] rig_set_ptt" when it hands the command to
    // Hamlib, so a hold between the two (K7RIE: 1.3 s and 7.4 s late
    // key-ups through flrig, 2026-10-26) is attributable from the log
    // alone, against CAT Watch's arrival time.
    {
        qint64 const nowMs =
            DriftingDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
        unsigned const periodMs = JS8::Submode::periodMS(m_nSubMode);
        qCWarning(mainwindow_js8).nospace()
            << "[PTT] commanded " << (on ? "on" : "off")
            << " secInPeriod=" << (periodMs ? (nowMs % periodMs) / 1000.0 : -1.0)
            << " holdPtt=" << m_config.hold_ptt()
            << " heldBetweenFrames=" << m_pttHeldBetweenFrames;
    }
    if (!on) m_pttHeldBetweenFrames = false; // [flrig reservation] dropped

    // [cbtimes 2026-12-04] the playback stream's late-callback list says
    // for each late callback whether Subspace had the radio keyed: this
    // is the one place PTT is commanded, so it is told here (an atomic
    // store; the object lives on the audio thread). The Settings window's
    // own "Test PTT" button keys without a transmission and is not told.
    m_soundOutput->setRadioKeyed(on);

    Q_EMIT m_config.transceiver_ptt(on);

    // emit to network
    sendNetworkMessage(
        "RIG.PTT", on ? "on" : "off",
        {
            {"_ID", QVariant(-1)},
            {"PTT", QVariant(on)},
            {"UTC",
             QVariant(
                 DriftingDateTime::currentDateTimeUtc().toMSecsSinceEpoch())},
        });
}

void UI_Constructor::emitTones() {
    if (!canSendNetworkMessage()) {
        return;
    }

    // emit tone numbers to network
    QVariantList t;
    for (int i = 0; i < JS8_NUM_SYMBOLS; i++) {
        // qCDebug(mainwindow_js8) << "tone" << i << "=" << itone[i];
        t.append(QVariant((int)itone[i]));
    }

    sendNetworkMessage("TX.FRAME", "", {{"_ID", QVariant(-1)}, {"TONES", t}});
}

void UI_Constructor::udpNetworkMessage(Message const &message) {
    if (!m_config.udpEnabled()) {
        return;
    }

    if (!m_config.accept_udp_requests()) {
        return;
    }

    networkMessage(message);
}

void UI_Constructor::tcpNetworkMessage(Message const &message) {
#if 0  // TCP diagnostic logging — enable for JS8 Spotter debugging
    qWarning() << "[TCP-RX] type=" << message.type()
               << "value=" << message.value().left(100)
               << "tcpEnabled=" << m_config.tcpEnabled()
               << "acceptTcp=" << m_config.accept_tcp_requests();
#endif
    if (!m_config.tcpEnabled()) {
        return;
    }

    if (!m_config.accept_tcp_requests()) {
        return;
    }

    networkMessage(message);
}

void networkMessage(); // JS8_Mainwindow/networkMessage.cpp

bool UI_Constructor::canSendNetworkMessage() {
    return m_config.udpEnabled() || m_config.tcpEnabled() || m_remoteEnabled;
}

void UI_Constructor::sendNetworkMessage(QString const &type,
                                        QString const &message) {
    if (!canSendNetworkMessage()) {
        return;
    }

    auto m = Message(type, message);

    if (m_config.udpEnabled()) {
        m_messageClient->send(m);
    }

    if (m_config.tcpEnabled()) {
        m_messageServer->send(m);
    }
}

void UI_Constructor::sendNetworkMessage(QString const &type,
                                        QString const &message,
                                        QVariantMap const &params) {
    if (!canSendNetworkMessage()) {
        return;
    }

    // Log outgoing RX notifications for TCP API debugging
#if 0  // TCP diagnostic logging — enable for JS8 Spotter debugging
    if (type.startsWith("RX.") || type.startsWith("TX."))
        qWarning() << "[TCP-TX]" << type << "msg=" << message.left(60);
#endif

    QVariantMap sent = params;
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-17, API point 2] Every REPLY (a request's _ID,
    // not -1) says which mode the station is in, so a client learns
    // JTTY from any answer. A new key only: no existing field changes.
    if (sent.contains("_ID") && sent.value("_ID").toLongLong() != -1 &&
        !sent.contains("MODE"))
        sent.insert("MODE", jttyMode() ? QStringLiteral("JTTY")
                                       : QStringLiteral("JS8"));
#endif

    auto m = Message(type, message, sent);

    // [operator 2026-11-09] a reply goes back where its request came from:
    // the answer to a phone request to the phone only, never to the UDP
    // and TCP clients (a snapshot or a waterfall picture is over a UDP
    // datagram, and no other client asked)
    if (m_remoteEnabled && m_remoteServer && m.id() > 0 &&
        m_phoneRequestIds.contains(m.id())) {
        m_remoteServer->send(m);
        return;
    }

    if (m_config.udpEnabled()) {
        m_messageClient->send(m);
    }

    if (m_config.tcpEnabled()) {
        m_messageServer->send(m);
    }

    // [phone remote] the same events, to the phone
    if (m_remoteEnabled && m_remoteServer) {
        m_remoteServer->send(m);
    }
}

void UI_Constructor::pskReporterError(QString const &message) {
    qCDebug(mainwindow_js8) << "PSK Reporter Error:" << message;

    showStatusMessage(tr("Spotting to PSK Reporter unavailable"));
}

void UI_Constructor::setRig(Frequency f) {
    if (f) {
        m_freqNominal = f;
        m_freqTxNominal = m_freqNominal - m_XIT;
        // [entryoffset] any later dial request ends an API move that
        // brought its own offset (RIG.SET_FREQ sets the mark after this)
        m_offsetGivenDial = 0;
    }
    // [#249] every frequency request the GUI makes, with its state
    qCDebug(mainwindow_js8) << "[CAT] setRig f=" << f
                            << "nominal=" << m_freqNominal
                            << "txNominal=" << m_freqTxNominal
                            << "rig=" << m_rigState.frequency()
                            << "transmitting=" << m_transmitting
                            << "monitoring=" << m_monitoring;

    if (m_transmitting && !m_config.tx_qsy_allowed())
        return;

    // [#326 rigbox, 2026-10-28] a QUERY, as the sibling setXIT asks. This
    // used to be transceiver_online() = have_rig() = open_rig(), which
    // with the rig closed by a failure CREATED AND STARTED a new
    // transceiver on every frequency set; its failure re-entered the
    // Rig Control Error box ("QDialog::exec: Recursive call detected")
    // and tore transceivers down under each other (double free, Ron's
    // bench 2026-10-28). Re-opening is rigOpen's job alone: startup,
    // Settings accept, the one automatic retry, the box's Retry, the
    // CAT button.
    if ((m_monitoring || m_transmitting) && m_config.is_transceiver_online()) {
        if (m_config.split_mode()) {
            Q_EMIT m_config.transceiver_tx_frequency(m_freqTxNominal);
        }

        Q_EMIT m_config.transceiver_frequency(m_freqNominal);
    }
}

/**
 * @brief Update and send station status
 *
 * Sends station status updates to both WSJT-X protocol clients (if enabled)
 * and native JSON API clients (if not conflicting). When WSJT-X protocol
 * is enabled on the same port/address as the native JSON API, the native
 * JSON messages are skipped to avoid conflicts.
 */
void UI_Constructor::statusUpdate() {
    // Send WSJT-X Status message if protocol is enabled
    if (m_wsjtxMessageMapper && m_config.wsjtx_protocol_enabled()) {
        QString dx_call = callsignSelected();
        QString dx_grid = "";
        if (!dx_call.isEmpty() && m_callActivity.contains(dx_call)) {
            dx_grid = m_callActivity[dx_call].grid;
        }
        QString mode = JS8::Submode::name(m_nSubMode);
        QString tx_message = m_transmitting ? m_currentMessage : "";

        m_wsjtxMessageMapper->sendStatusUpdate(
            dialFrequency(), freq(),
            "JS8", // mode
            dx_call, m_config.my_callsign(), m_config.my_grid(), dx_grid,
            true, // tx_enabled - JS8Call always allows TX when not in
                  // special modes
            m_transmitting,
            m_decoderBusy || m_monitoring, // decoding
            tx_message);
    }

    // Send native JSON message only if not conflicting with WSJT-X
    if (canSendNetworkMessage()) {
        // Don't send JSON if WSJT-X is enabled on the same port/address
        bool skip_json = false;
        if (m_config.wsjtx_protocol_enabled() &&
            m_config.wsjtx_server_port() == m_config.udp_server_port() &&
            m_config.wsjtx_server_name() == m_config.udp_server_name()) {
            skip_json = true;
        }

        if (!skip_json) {
            sendNetworkMessage("STATION.STATUS", "",
                               {
                                   {"FREQ", QVariant(dialFrequency() + freq())},
                                   {"DIAL", QVariant(dialFrequency())},
                                   {"OFFSET", QVariant(freq())},
                                   {"SPEED", QVariant(m_nSubMode)},
                                   {"SELECTED", QVariant(callsignSelected())},
                               });
        }
    }
}

void UI_Constructor::childEvent(QChildEvent *e) {
    if (e->child()->isWidgetType()) {
        switch (e->type()) {
        case QEvent::ChildAdded:
            add_child_to_event_filter(e->child());
            break;
        case QEvent::ChildRemoved:
            remove_child_from_event_filter(e->child());
            break;
        default:
            break;
        }
    }
    QMainWindow::childEvent(e);
}

// add widget and any child widgets to our event filter so that we can
// take action on key press ad mouse press events anywhere in the main
// window
void UI_Constructor::add_child_to_event_filter(QObject *target) {
    if (target && target->isWidgetType()) {
        target->installEventFilter(this);
    }
    auto const &children = target->children();
    for (auto iter = children.begin(); iter != children.end(); ++iter) {
        add_child_to_event_filter(*iter);
    }
}

// recursively remove widget and any child widgets from our event filter
void UI_Constructor::remove_child_from_event_filter(QObject *target) {
    auto const &children = target->children();
    for (auto iter = children.begin(); iter != children.end(); ++iter) {
        remove_child_from_event_filter(*iter);
    }
    if (target && target->isWidgetType()) {
        target->removeEventFilter(this);
    }
}

void UI_Constructor::resetIdleTimer() {
    if (m_idleMinutes) {
        m_idleMinutes = 0;
        qCDebug(mainwindow_js8) << "idle" << m_idleMinutes << "minutes";
    }
}

// [TODO #322/#331] See the header. Called from the box's textChanged
// and from the AUTO toggle: text in the box restarts the countdown, an
// empty box stops it. [operator 2026-10-31] Only while auto-replies are
// enabled -- with AUTO off the text blocks nothing, so it stays. The
// setting is read each time, so a change in Settings applies at the
// next change to the box.
void UI_Constructor::armClearOutgoing() {
    int const secs = m_config.clear_outgoing_secs();
    if (secs <= 0 || ui->extFreeTextMsgEdit->toPlainText().isEmpty() ||
        !ui->actionModeAutoreply->isChecked()) {
        m_clearOutgoingTimer.stop();
        return;
    }
    m_clearOutgoingTimer.start(secs * 1000);
}

// [TODO #331] A parked auto-reply: the box holds exactly the text the
// queue drain placed there as an auto-reply, nothing is being sent, and
// the operator has not touched it (an edit makes the text differ from
// the snapshot; a send clears the snapshot). Such text is replaceable
// by the next auto-reply -- it is not something the operator typed.
bool UI_Constructor::boxHoldsParkedAutoReply() {
    return m_lastQueueInjectedAutoReply && !m_lastQueueInjectedText.isEmpty() &&
           ui->extFreeTextMsgEdit->toPlainText() == m_lastQueueInjectedText &&
           !m_transmitting && !ui->startTxButton->isChecked() &&
           !isMessageQueuedForTransmit();
}

void UI_Constructor::clearOutgoingNow() {
    // [TODO #331] the box is busy: a send is running or ARQ owns it.
    // Not skipped: the full countdown runs again (a deferral until the
    // box is free, so kept FT2 text still goes).
    if (m_transmitting || ui->startTxButton->isChecked() ||
        ui->extFreeTextMsgEdit->isReadOnly()) {
        qCDebug(mainwindow_js8) << "[CLEAR-OUTGOING] deferred: box busy";
        armClearOutgoing();
        return;
    }
    bool latchDropped = false;
#ifdef JS8_ENABLE_JTTY
    if (ui->queryButton->isChecked()) {           // "Directed to"
        ui->queryButton->setChecked(false);       // its toggle takes the address out
        latchDropped = true;
    }
#endif
    bool const hadText = !ui->extFreeTextMsgEdit->toPlainText().isEmpty();
    if (hadText)
        ui->extFreeTextMsgEdit->clear();
    if (hadText || latchDropped)
        qCWarning(mainwindow_js8) << "[CLEAR-OUTGOING]"
                                  << m_config.clear_outgoing_secs() / 60
                                  << "min after the last change: box cleared="
                                  << hadText
                                  << "directed-to dropped=" << latchDropped;
}

void UI_Constructor::incrementIdleTimer() {
    m_idleMinutes++;
    qCDebug(mainwindow_js8)
        << "increment idle to" << m_idleMinutes << "minutes";
}

void UI_Constructor::tx_watchdog(bool triggered) {
    auto prior = m_tx_watchdog;
    m_tx_watchdog = triggered;
    if (triggered) {
        m_isTimeToSend = false;
        if (m_tune)
            stop_tuning();
        if (m_auto)
            auto_tx_mode(false);
        stopTx();
        tx_status_label.setStyleSheet(
            "QLabel{background-color: #000000; color:#ffffff; }");
        tx_status_label.setText("Idle timeout");

        // if the watchdog is triggered...we're no longer active
        bool wasAuto = ui->actionModeAutoreply->isChecked();
        bool wasHB = ui->hbMacroButton->isChecked();
        bool wasCQ = ui->cqMacroButton->isChecked();

        // save the button states
        ui->actionModeAutoreply->setChecked(false);
        if (wasHB)
            qWarning() << "[HAIL-DIAG] loop cancelled: idle watchdog after"
                        << m_config.watchdog() << "minutes";
        ui->hbMacroButton->setChecked(false);
        ui->cqMacroButton->setChecked(false);

        // clear the tx queues
        resetMessageTransmitQueue();

        QMessageBox *msgBox = new QMessageBox(this);
        msgBox->setIcon(QMessageBox::Information);
        msgBox->setWindowTitle("Idle Timeout");
        msgBox->setInformativeText(
            QString("You have been idle for more than %1 minutes.")
                .arg(m_config.watchdog()));
        msgBox->addButton(QMessageBox::Ok);

        connect(msgBox, &QMessageBox::finished, this,
                [this, wasAuto, wasHB, wasCQ](int /*result*/) {
                    // restore the button states
                    ui->actionModeAutoreply->setChecked(wasAuto);
                    ui->hbMacroButton->setChecked(wasHB);
                    ui->cqMacroButton->setChecked(wasCQ);

                    this->tx_watchdog(false);
                });
        msgBox->setModal(true);
        msgBox->show();
    }
    if (prior != triggered)
        statusUpdate();
}

void UI_Constructor::write_frequency_entry(QString const &file_name) {
    if (!m_config.write_logs()) {
        return;
    }

    // Write freq changes to ALL.TXT only below 30 MHz.
    QFile f2{m_config.writeable_data_dir().absoluteFilePath(file_name)};
    if (f2.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Append)) {
        QTextStream out(&f2);
        out << DriftingDateTime::currentDateTimeUtc().toString(
                   "yyyy-MM-dd hh:mm:ss")
            << "  " << qSetRealNumberPrecision(12) << (m_freqNominal / 1.e6)
            << " MHz  "
            << "JS8" << Qt::endl;
        f2.close();
    } else {
        QTimer::singleShot(0, [this,
                               message = tr("Cannot open \"%1\" for append: %2")
                                             .arg(f2.fileName())
                                             .arg(f2.errorString())] {
            JS8MessageBox::warning_message(this, tr("Log File Error"), message);
        });
    }
}

void UI_Constructor::write_transmit_entry(QString const &file_name) {
    if (!m_config.write_logs()) {
        return;
    }

    QFile f{m_config.writeable_data_dir().absoluteFilePath(file_name)};
    if (f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Append)) {
        QTextStream out(&f);
        auto time = DriftingDateTime::currentDateTimeUtc();
        time = time.addSecs(-(time.time().second() % m_TRperiod));
        auto dt =
            DecodedText(m_currentMessage, m_currentMessageBits, m_nSubMode);
        out << time.toString("yyyy-MM-dd hh:mm:ss") << "  Transmitting "
            << qSetRealNumberPrecision(12) << (m_freqNominal / 1.e6) << " MHz  "
            << "JS8"
            << ":  " << dt.message() << Qt::endl;
        f.close();
    } else {
        QTimer::singleShot(0, [this,
                               message = tr("Cannot open \"%1\" for append: %2")
                                             .arg(f.fileName())
                                             .arg(f.errorString())] {
            JS8MessageBox::warning_message(this, tr("Log File Error"), message);
        });
    }
}

#ifdef JS8_ENABLE_JTTY
/******************************************************************************/
// [JTTY] Experimental bridge receiver (ENABLE_JTTY): driver and delivery.
//
// The receiver is JS8_Mode/jtty_receiver.cpp, a port of WSJT-X's
// jtty_mdecode + jtty_receive_context, gated bit-exact against upstream.
// It reads the same L2 ring the Subspace async decoder reads (fed
// unconditionally by Detector.cpp, with m_l2RingPos as the absolute 12 kHz
// sample position it needs), runs on its own worker, and never enters the
// JS8 decode event path: a JTTY message is not a submode, so it must not
// reach the speed table, the dedup rings or ARQ.
/******************************************************************************/

// [operator 2026-10-12] The receiver always runs in a JTTY build; the
// "Decode JTTY" setting was dropped.
void UI_Constructor::jttyTryDecode() {
    if (m_jttyDecoding || m_transmitting) return;

    // [operator 2026-10-23, KR1FLE diag: "receiver fell behind" x5 on a busy
    // PC] A MAGNET station never uses JTTY (applyMagnetJttyVisibility hides
    // it), so it does not carry the receiver's work. The latch can set
    // mid-session: the next tick closes an open session.
    if (m_superSpotterSeen) {
        if (m_jttySessionOpen && m_jttyReceiver) {
            m_jttyReceiver->end(JTTY::UPDATE_EXPIRED);
            m_jttySessionOpen = false;
            qCWarning(mainwindow_js8)
                << "[JTTY] MAGNET station: receiver stopped, session" << m_jttySession;
        }
        return;
    }

    std::int64_t const pos = m_l2RingPos.load(std::memory_order_acquire);
    int const validSamples =
        (pos < FT2_L2_RINGSIZE) ? static_cast<int>(pos) : FT2_L2_RINGSIZE;
    if (validSamples <= 0) return;
    std::int64_t const firstSample = pos - validSamples;

    if (!m_jttyReceiver) {
        m_jttyReceiver = std::make_unique<JTTY::Receiver>();
        m_jttyReceiver->setWideCoverage(true);
    }
    if (!m_jttySessionOpen) {
        m_jttyReceiver->begin(++m_jttySession, 0, pos, 384);
        m_jttySessionOpen = true;
        qCWarning(mainwindow_js8) << "[JTTY] receiver started, session"
                                  << m_jttySession << "at sample" << pos;
    }

    // Snapshot the ring exactly as l2TryDecode does.
    auto buf = std::make_shared<std::vector<std::int16_t>>(validSamples);
    std::int64_t const ringStart = (pos - validSamples) % FT2_L2_RINGSIZE;
    for (int i = 0; i < validSamples; ++i)
        (*buf)[i] = m_l2RingBuf[(ringStart + i) % FT2_L2_RINGSIZE];

    // Channel 0 spans the decode range clamped to upstream's own search
    // limits (rjtty.f90: nfa=200, nfb=2800); the receiver adds the two
    // fixed channels at 1350 and 1650 Hz inside it. [499.9 ghost census,
    // 2026-10-12] With the full 0-5000 Hz passband, 7 of 302 decodes were
    // ghosts and ALL seven sat below 300 Hz at the SNR floor -- a region
    // upstream never searches.
    int const nfa = std::max(dec_data.params.nfa, 200);
    int const nfb = std::min(dec_data.params.nfb, 2800);
    if (nfb - nfa < 100) return;
    // [499.28, operator: "faithful gates, full coverage"] Channel 0 is
    // our own offset +- F Tol with the reference's loose gate, as WSJT-X
    // runs it (centre = Rx frequency, tolerance = its F Tol box, default
    // 50); the rest of the span is covered by 300 Hz windows under the
    // reference's strict wide-channel gate (setWideCoverage). The old
    // full-span channel 0 ran the loose gate over the whole band -- the
    // ghost mechanism.
    float const f0 = static_cast<float>(std::clamp(freq(), nfa, nfb));
    float const ftol = static_cast<float>(m_wideGraph->jttyFtol());
    auto const dial = static_cast<std::int64_t>(operatingDial());

    m_jttyDecoding = true;
    m_jttyWatcher.setFuture(QtConcurrent::run(
        [this, buf, firstSample, pos, nfa, nfb, f0, ftol, dial]() {
            std::vector<JTTY::MessageUpdate> updates;
            try {
                QElapsedTimer passClock;
                passClock.start();
                int const r = m_jttyReceiver->process(
                    buf->data(), static_cast<int>(buf->size()), firstSample,
                    pos, 8, nfa, nfb, f0, ftol);
                // [operator 2026-10-23] A pass slower than the audio it
                // covered is how the receiver falls behind: each step is a
                // quarter frame, 59 * 384 / 4 samples at 12 kHz = 472 ms.
                qint64 const passMs = passClock.elapsed();
                if (r > 0 && passMs > r * 472)
                    qCWarning(mainwindow_js8)
                        << "[JTTY] slow pass:" << passMs << "ms for" << r
                        << "step(s) =" << (r * 472) << "ms of audio, span" << nfa
                        << "-" << nfb << "Hz";
                if (r == -2) {
                    // The ring moved past the receiver's reach-back window
                    // (this worker fell behind): close out and restart here.
                    m_jttyReceiver->end(JTTY::UPDATE_EXPIRED);
                    m_jttyReceiver->begin(++m_jttySession, 0, pos, 384);
                    qCWarning(mainwindow_js8)
                        << "[JTTY] receiver fell behind the ring; restarted at sample" << pos;
                }
                std::vector<JTTY::MessageUpdate> batch;
                while (m_jttyReceiver->takeUpdates(batch, 16) > 0)
                    updates.insert(updates.end(), batch.begin(), batch.end());
            } catch (std::exception const &e) {
                qCWarning(mainwindow_js8) << "[JTTY] receiver exception:" << e.what();
            }
            if (!updates.empty())
                QMetaObject::invokeMethod(this, [this, updates, dial]() {
                    for (auto const &u : updates) processJttyUpdate(u, dial);
                }, Qt::QueuedConnection);
        }));
}

void UI_Constructor::jttyDecodeDone() { m_jttyDecoding = false; }

// GUI thread. A message is shown once, when it closes: complete, or cut
// off by a gap or by reception ending with text already in hand.
// [operator 2026-10-12/13; audit M12 2026-10-14] THE line-join rule,
// one copy for the live map and for the JTTY.TXT history: a message at
// `offset` takes over EVERY line within kJttyLineMergeHz (a CHOSEN
// constant: WSJT-X's continuation tolerance, the spread measured in
// #297), nearest first; the joined items are re-sorted by time. Returns
// the keys joined, nearest first, for the caller's own bookkeeping.
static constexpr int kJttyLineMergeHz = 10;
template <typename Map>
static QList<int> jttyJoinLines(Map &map, int offset) {
    // (never name it "near": <windows.h> defines near as a macro)
    QList<int> joining;
    for (auto it = map.constBegin(); it != map.constEnd(); ++it)
        if (it.key() != offset && qAbs(it.key() - offset) <= kJttyLineMergeHz)
            joining.append(it.key());
    std::sort(joining.begin(), joining.end(), [offset](int a, int b) {
        return qAbs(a - offset) < qAbs(b - offset);
    });
    for (int const prev : joining)
        map[offset].append(map.take(prev));
    if (!joining.isEmpty()) {
        auto &items = map[offset];
        std::stable_sort(items.begin(), items.end(),
                         [](auto const &a, auto const &b) {
                             return a.utcTimestamp < b.utcTimestamp;
                         });
    }
    return joining;
}

static QString jttyBareWord(QString w); // defined with the sender rules below

// [operator 2026-10-22] WSJT-X's rule for its live-entry filler in received
// JTTY text (Jtty::stripJttyFillerText, ported to lib/jtty/jtty_filler.f90 in
// 3.3.0-beta4): each run of one or more "<<<<<" blocks, with the blanks
// before, between and after them, becomes one space; then the text is
// trimmed and every inner run of whitespace becomes one space (Qt's
// simplified(), as theirs). A sender typing live transmits the filler while
// it waits for keystrokes; it is never message text.
static QString jttyStripFiller(QString const &text) {
    static QRegularExpression const filler(
        QStringLiteral(R"([\t\n\v\f\r ]*(?:<<<<<[\t\n\v\f\r ]*)+)"));
    QString s = text;
    s.replace(filler, QStringLiteral(" "));
    return s.simplified();
}

void UI_Constructor::processJttyUpdate(JTTY::MessageUpdate const &u,
                                       std::int64_t dial) {
    // [operator 2026-10-22] WSJT-X's live-entry filler "<<<<<" removed, as
    // its own receivers do (94 such messages in JTTY.TXT, shown raw before)
    QString const text = jttyStripFiller(QString::fromStdString(u.text));
    QDateTime const now = DriftingDateTime::currentDateTimeUtc();
    int const offset = static_cast<int>(std::lround(u.frequency));
    char const *word = u.terminal == JTTY::UPDATE_COMPLETE          ? "complete"
                       : u.terminal == JTTY::UPDATE_EXPIRED         ? "expired"
                       : u.terminal == JTTY::UPDATE_RECEPTION_ENDED ? "ended"
                                                                     : "growing";
    qCDebug(mainwindow_js8) << "[JTTY]" << word << "id" << u.messageId
                            << "f1" << u.frequency << "snr" << u.snr << text;

    // One band-activity item of this message: the growing one (First only
    // -- the JS8 "still in progress" mark) and the final one (First|Last)
    // are built the same way.
    auto const makeItem = [&](int bits) {
        ActivityDetail d = {};
        d.isLowConfidence = false;
        d.isCompound = false;
        d.isDirected = false;
        d.isBuffered = false;
        // A JTTY message arrives whole: first and last frame in one. The
        // band-activity renderer appends the end-of-message marker to a
        // row whose last item carries Last (band activity only, as JS8).
        d.bits = bits;
        d.dial = static_cast<int>(dial);
        d.offset = offset;
        // [operator 2026-10-13] The stored piece carries its own
        // separator, as a JS8 frame does: the band-activity row joins a
        // line's items with nothing between, and two JTTY messages met as
        // "PQRSTUVWXY". The row's rstrip drops the last one. Parsers split
        // on whitespace.
        d.text = text + QLatin1Char(' ');
        d.utcTimestamp = now;
        // [jttycont] When the message's first frame began: the latest
        // frame ends about now, and frames are 1.888 s apart.
        d.startUtc = now.addMSecs(
            -qRound64((u.latestTsync - u.startTsync + 1.888) * 1000.0));
        d.snr = u.snr;
        d.snrSuspect = false;
        d.shouldDisplay = true;
        d.tdrift = 0.0f;
        d.submode = Varicode::JS8CallJTTY;
        d.absPos = 0;
        return d;
    };
    // [operator 2026-10-12] One station, one line: messages at 1256,
    // 1257 and 1258 Hz each opened a bucket of their own. The JS8
    // insert migrates the nearest existing bucket to a new offset
    // within the receive tolerance; this is that counterpart for the
    // JTTY map. 10 Hz is a CHOSEN constant: WSJT-X's own continuation
    // tolerance between frames, and the spread measured in #297. The
    // bucket's callsign assignment and an armed pick move with it.
    // [operator 2026-10-13, log 17:24-17:56] EVERY line within the
    // tolerance joins, not only the nearest: two lines born 16 Hz apart
    // (1519, 1503) each followed its newest message and ended 3 Hz
    // apart (1512, 1509), still two lines, because a message joined a
    // line but a line never joined a line. Nearest first, so its
    // callsign assignment and armed pick are the ones that survive.
    auto const placeOnLine = [&](ActivityDetail const &d) {
        QList<int> const joined = jttyJoinLines(m_jttyActivity, offset);
        for (int const prev : joined) {
            qCWarning(mainwindow_js8) << "[JTTY] line" << prev << "->" << offset
                                      << "joined=" << joined.size();
            if (m_jttyRowCall.contains(prev)) {
                if (!m_jttyRowCall.contains(offset))
                    m_jttyRowCall[offset] = m_jttyRowCall.value(prev);
                m_jttyRowCall.remove(prev);
            }
            if (m_jttyPickOffset == prev) m_jttyPickOffset = offset;
        }
        m_jttyActivity[offset].append(d);
    };
    // [jttyband, operator 2026-10-20: "do it the js8 way"] The growing
    // item of a message, found by the time it was placed (a line may have
    // migrated to another offset meanwhile). nullptr when gone (cleared).
    auto const growingItem = [&](QDateTime const &placed) -> ActivityDetail * {
        for (auto it = m_jttyActivity.begin(); it != m_jttyActivity.end(); ++it)
            for (auto &d : it.value())
                if (d.utcTimestamp == placed && d.submode == Varicode::JS8CallJTTY &&
                    !(d.bits & Varicode::JS8CallLast))
                    return &d;
        return nullptr;
    };
    // [jttyprogress, operator 2026-10-20: "best to wait for second frame"]
    // A message is printed in the conversation window AS IT GROWS, from
    // its SECOND frame -- a one-frame ghost never reaches it, so nothing
    // false flickers in. The same gates as a complete message: this dial,
    // JTTY shown here, not at the -17 dB floor (the first frame's SNR,
    // fixed), not a JS8-form line in JTTY mode (band activity only there),
    // and the conversation rule (near my offset, or names my station).
    // The line is rewritten in place on every frame; the final update
    // below finishes or removes it. Nothing else (band activity, map,
    // spots, API) sees a message before it is complete.
    if (u.terminal == JTTY::UPDATE_GROWING) {
        bool const secondFrame = u.latestTsync > u.startTsync;
        bool const js8FormText = text.simplified()
                                     .section(QLatin1Char(' '), 0, 0)
                                     .endsWith(QLatin1Char(':'));
        bool const visible =
            !text.isEmpty() && secondFrame &&
            decodeDialIsCurrent(static_cast<int>(dial)) && jttyDecodesShown() &&
            u.snr > static_cast<int>(JTTY::SNR_FLOOR_DB);
        if (!visible) return;

        // [jttyband] Band activity, every station, the JS8 way: ONE item
        // without Last, its text replaced by the whole message so far on
        // every frame (JTTY re-sends the whole text, it may correct it).
        // The final update removes it and places the finished item.
        auto &g = m_jttyGrowing[u.messageId];
        if (ActivityDetail *d = g.placed.isValid() ? growingItem(g.placed) : nullptr) {
            d->text = text + QLatin1Char(' ');
            d->snr = u.snr;
        } else {
            placeOnLine(makeItem(Varicode::JS8CallFirst));
            g.placed = now;
        }

        // [operator 2026-10-20] The callsign label goes on the waterfall
        // at the second frame -- the sender the message names by its own
        // form only, never a borrowed or guessed one. Nothing else (call
        // list, map, spot) is told before the message is complete.
        if (!g.labeled) {
            bool ownForm = false;
            QString const sender = jttyLineSender(text, &ownForm);
            if (ownForm && !sender.isEmpty()) {
                m_wideGraph->setCallsignOverlayEnabled(m_config.show_calls_on_waterfall());
                m_wideGraph->annotateCall(sender, offset, Varicode::JS8CallJTTY);
                g.labeled = true;
                qWarning() << "[JTTYLABEL] second frame id" << u.messageId
                           << sender << "at" << offset;
            }
        }

        // The conversation window: the conversation rule on top.
        // [operator 2026-10-21: "that's exactly how js8 speeds work"] In
        // JS8 mode a "CALL: ..." line grows too and is finished in place
        // (a real command, handed to the command path, replaces it there);
        // in JTTY mode it stays band activity only, as the final rule says.
        // [jttyfollow, operator 2026-10-27] ...or a piece that continues a
        // message already in the window (the JS8 buffer's memory: once a
        // station has addressed me, its following pieces print too)
        JttyProvisionalLine contProbe;
        if (!(js8FormText && jttyMode()) &&
            (std::abs(offset - freq()) <=
                 JS8::Submode::rxThreshold(Varicode::JS8CallJTTY) ||
             jttyLineNamesMe(text) ||
             m_jttyProvisional.contains(u.messageId) ||
             jttyContinuationLine(offset, &contProbe))) {
            auto const it = m_jttyProvisional.constFind(u.messageId);
            if (!(it != m_jttyProvisional.constEnd() &&
                  rewriteRxLineText(it->offset, it->date,
                                    jttyJoinedText(it->prefix, text),
                                    Varicode::JS8CallJTTY))) {
                // [jttyappend, operator 2026-10-27] A piece the continuation
                // rule gives to the previous message's sender grows ON that
                // message's conversation line, as the band-activity row
                // already shows them together (WD9DUI: "AND DECODED." was a
                // from-less line of its own in his window).
                JttyProvisionalLine prev;
                if (jttyContinuationLine(offset, &prev) &&
                    rewriteRxLineText(prev.offset, prev.date,
                                      jttyJoinedText(prev.prefix, text),
                                      Varicode::JS8CallJTTY)) {
                    m_jttyProvisional.insert(u.messageId, prev);
                } else {
                    displayTextForFreq(text, offset, now, false, true, true,
                                       Varicode::JS8CallJTTY);
                    m_jttyProvisional.insert(u.messageId, {offset, now, QString()});
                }
            }
        }
        displayBandActivity();
        return;
    }
    // The final update: a provisional line of this message is finished in
    // place by the conversation print below, or -- if the message ends up
    // hidden, dropped, or handed to the command path -- erased on the way
    // out, so the window never keeps a line the final rules reject.
    std::optional<JttyProvisionalLine> provisional;
    if (auto const p = m_jttyProvisional.constFind(u.messageId);
        p != m_jttyProvisional.constEnd()) {
        provisional = *p;
        m_jttyProvisional.erase(p);
    }
    bool provisionalUsed = false;
    // [jttyband] the growing band-activity item goes now: the finished
    // item is placed below exactly as before, or -- hidden after all --
    // not at all, and the table is redrawn either way
    JttyGrowing const growing = m_jttyGrowing.take(u.messageId);
    bool growingRemoved = false;
    if (growing.placed.isValid()) {
        for (auto it = m_jttyActivity.begin(); it != m_jttyActivity.end(); ++it) {
            auto &line = it.value();
            for (int i = 0; i < line.size(); ++i)
                if (line[i].utcTimestamp == growing.placed &&
                    line[i].submode == Varicode::JS8CallJTTY &&
                    !(line[i].bits & Varicode::JS8CallLast)) {
                    line.removeAt(i);
                    growingRemoved = true;
                    break;
                }
            if (growingRemoved) {
                if (line.isEmpty()) m_jttyActivity.erase(it);
                break;
            }
        }
    }
    auto const dropProvisional = qScopeGuard([&] {
        if (provisional && !provisionalUsed) {
            // [jttyappend] a line shared with earlier pieces goes back to
            // them; only a line of this message's own is erased
            if (!provisional->prefix.isEmpty())
                rewriteRxLineText(provisional->offset, provisional->date,
                                  QStringLiteral("%1 %2 ").arg(provisional->prefix,
                                                               m_config.eot()),
                                  Varicode::JS8CallJTTY);
            else
                eraseRxLineForMessage(provisional->offset, provisional->date);
        }
        if (growingRemoved) displayBandActivity();
    });
    if (text.isEmpty()) return;

    writeJttyTxt(QStringLiteral("%1 %2 %3 %4  %5")
                     .arg(now.toString(QStringLiteral("yyyy-MM-dd hh:mm:ss")))
                     .arg(u.snr, 3)
                     .arg(offset, 5)
                     .arg(QString::fromLatin1(word), -8)
                     .arg(text),
                 dial); // [audit M12] the decode's own dial heads it

    // [audit M8, operator 2026-10-14] The JS8 path's rule (#235 rule 9):
    // a message decoded on another dial -- the decode began before a
    // retune -- stays out of the band table, the conversation window,
    // the label, the map, the spot and the monitors: its offset belongs
    // to the old dial. The on-air record above keeps it.
    if (!decodeDialIsCurrent(static_cast<int>(dial))) {
        qCWarning(mainwindow_js8) << "[JTTY] message dropped: decode dial"
                                  << dial << "!= dial" << operatingDial()
                                  << "text=" << text.left(24);
        return;
    }

    // [operator 2026-10-15, truth table] JTTY decodes are not shown where
    // JTTY is not used: a MAGNET station, or a JS8-only / unlisted
    // frequency with "Enable decoding of JTTY speed" off. Nothing the
    // operator sees gets them; the on-air record above keeps them.
    if (!jttyDecodesShown()) {
        qCDebug(mainwindow_js8) << "[JTTY] decode hidden (JTTY not shown here):"
                                << offset << "Hz" << text;
        return;
    }

    // [operator 2026-10-14, "#2"] Floor-level false decodes from the
    // band-wide search we run and WSJT-X does not: a ONE-FRAME message at
    // -16 dB or below, outside WSJT-X's own 1200-1800 Hz channels and
    // outside our offset +- F Tol, is kept out of everything the operator
    // sees. Measured 2026-10-14 in JTTY.TXT: ~35 false decodes in 22 h,
    // all at -16/-17 dB, mostly one frame (7N0FFI AGN?, OD8MVT, }.KL).
    // -16 dB is CHOSEN from that census. The on-air record above keeps it.
    {
        bool const oneFrame = u.latestTsync == u.startTsync;
        bool const inWsjtxBand = offset >= 1200 && offset <= 1800;
        bool const inMyWindow =
            std::abs(offset - freq()) <= m_wideGraph->jttyFtol();
        // [operator 2026-10-15, "build it"] A decode REPORTED AT THE
        // FLOOR is hidden everywhere, any length: the floor is the
        // reference's own "weaker than the weakest sometimes-decodable
        // signal", and the census found 69 of 70 such decodes false (the
        // one real, IK7IMO, had decoded at -13 and -15 already).
        bool const atFloor = u.snr <= static_cast<int>(JTTY::SNR_FLOOR_DB);
        if (atFloor || (oneFrame && u.snr <= -16 && !inWsjtxBand && !inMyWindow)) {
            qCWarning(mainwindow_js8) << "[JTTY] floor decode hidden:" << offset
                                      << "Hz" << u.snr << "dB text=" << text;
            return;
        }
    }

    // Band activity row in the JTTY map, submode JTTY: displayBandActivity
    // renders it as JTTY; nothing else reads the map. (makeItem and
    // placeOnLine, above: one construction and one line-join for the
    // growing item and the finished one.)
    placeOnLine(makeItem(Varicode::JS8CallFirst | Varicode::JS8CallLast));
    // [audit D1, operator 2026-10-14] Old messages fall off their line,
    // as JS8's buckets drop old frames: past the operator's band-activity
    // aging (already hidden there), and in any case beyond
    // kJttyLineMaxMessages per line -- a CHOSEN constant, sized so a long
    // QSO keeps its whole history for the double-click and the monitor.
    {
        static constexpr int kJttyLineMaxMessages = 100;
        auto &line = m_jttyActivity[offset];
        int const aging = m_config.activity_aging();
        if (aging > 0) {
            while (line.size() > 1 &&
                   line.first().utcTimestamp.secsTo(now) / 60 >= aging)
                line.removeFirst();
        }
        while (line.size() > kJttyLineMaxMessages)
            line.removeFirst();
    }
    // [operator 2026-10-13; audit L6, 2026-10-14] A line that names my
    // station is highlighted in the "my call" colour like a JS8 directed
    // message: the SAME marker and the same two-minute timeout. Set
    // BEFORE the row is drawn (it was set at the end, so the row was
    // drawn untinted and redrawn a second later). A JS8-form line in
    // JTTY mode is band activity only and is not marked.
    {
        bool const js8FormLine = text.simplified()
                                     .section(QLatin1Char(' '), 0, 0)
                                     .endsWith(QLatin1Char(':'));
        if (jttyLineNamesMe(text) && !(jttyMode() && js8FormLine)) {
            // [operator 2026-10-19, JTTY mode only for now] the mark names
            // the sender -- by the band activity's own attribution, the
            // one authority -- so only that station's row turns red
            if (jttyMode()) {
                auto const &line = m_jttyActivity.value(offset);
                // [jttycont] listed by callsign, the 5 s continuation rule,
                // as the row the operator sees
                QString const sender =
                    line.isEmpty() ? QString()
                                   : jttyLineSenders(line, offset, bandListByCall()).last();
                markOffsetDirected(offset, /*isAllCall=*/false, &sender);
            } else {
                markOffsetDirected(offset, /*isAllCall=*/false);
            }
        }
    }
    displayBandActivity();

    // [operator 2026-10-17, API point 3] Every JTTY message the operator
    // sees goes to API clients under types of its own -- never a JS8
    // type an old client would act on. RX.JTTY.ACTIVITY always, and
    // RX.JTTY.DIRECTED as well when the message names my station. FROM
    // follows the display's rule: a sender the message names by a form;
    // in JTTY mode also the line's sender or the operator's pick (the JS8
    // mode never borrows one). A guessed sender is not sent.
    if (canSendNetworkMessage()) {
        bool ownForm = false;
        QString from = jttyLineSender(text, &ownForm);
        if (!ownForm) from.clear();
        auto const &line = m_jttyActivity.value(offset);
        // [jttycont] always the 5 s continuation rule
        if (from.isEmpty() && jttyMode() && !line.isEmpty())
            from = jttyLineSenders(line, offset, true).last();
        QString const to = line.isEmpty() ? QString() : jttyLineAddressees(line).last();
        QVariantMap const params = {
            {"_ID", QVariant(-1)},
            {"FREQ", QVariant(static_cast<quint64>(dial) + offset)},
            {"DIAL", QVariant(static_cast<quint64>(dial))},
            {"OFFSET", QVariant(offset)},
            {"SNR", QVariant(u.snr)},
            {"UTC", QVariant(now.toMSecsSinceEpoch())},
            {"COMPLETE", QVariant(u.terminal == JTTY::UPDATE_COMPLETE)},
            {"FROM", from},
            {"TO", to},
            {"MODE", jttyMode() ? QStringLiteral("JTTY") : QStringLiteral("JS8")},
            {"SPEED", QVariant(static_cast<int>(Varicode::JS8CallJTTY))},
        };
        sendNetworkMessage(QStringLiteral("RX.JTTY.ACTIVITY"), text, params);
        // [jttyfollow API, operator 2026-10-27] DIRECTED also for a piece
        // that continues a shown message whose text names my station: JS8's
        // RX.DIRECTED carries the whole assembled message, so a JTTY client
        // got the head as DIRECTED and the tail as plain ACTIVITY.
        JttyProvisionalLine apiProbe;
        bool const continuesToMe = jttyMode() &&
                                   jttyContinuationLine(offset, &apiProbe) &&
                                   jttyLineNamesMe(apiProbe.prefix);
        if (jttyLineNamesMe(text) || continuesToMe)
            sendNetworkMessage(QStringLiteral("RX.JTTY.DIRECTED"), text, params);
    }

    // [operator 2026-10-12] the line's speed indicator "J" says JTTY;
    // the text carries no pseudo-callsign prefix.
    // [operator 2026-10-13] The JS8 rule for the conversation window: a
    // line within the receive tolerance of OUR offset, or one that names
    // my station. Everything else is band activity only ("TU 73" at
    // 2076 and 1269 Hz printed while 1500 was selected).
    bool const namesMe = jttyLineNamesMe(text);
    bool const nearMyOffset =
        std::abs(offset - freq()) <= JS8::Submode::rxThreshold(Varicode::JS8CallJTTY);
    // [audit M7, operator 2026-10-14] A complete JS8-form command goes to
    // the command path, which prints it itself -- the JS8 receive path
    // skips directed frames for the same reason (processRxActivity).
    // Queued FIRST, so the line is printed once, by one of the two.
    // [operator 2026-10-12] In JTTY MODE, JS8-form traffic ("K9AVT: ...")
    // is shown in the band activity and nothing else: no conversation
    // line, label, map, spot, notification or command. Operators who
    // want it switch mode. [audit L3, 2026-10-14] Checked BEFORE the
    // conversation print, which used to come first.
    if (jttyMode() &&
        text.simplified().section(QLatin1Char(' '), 0, 0).endsWith(QLatin1Char(':'))) {
        qCDebug(mainwindow_js8) << "[JTTY] JS8-form line ignored in JTTY mode:" << text;
        return;
    }

    bool const queued = u.terminal == JTTY::UPDATE_COMPLETE &&
                        queueJttyCommand(text, u.snr, offset, dial, now);
    // [jttyfollow, operator 2026-10-27] a piece that continues a message
    // already in the window prints too, wherever its station's offset is
    JttyProvisionalLine contProbe;
    bool const continuesShown =
        (provisional && !provisional->prefix.isEmpty()) ||
        jttyContinuationLine(offset, &contProbe);
    if (!queued && (nearMyOffset || namesMe || continuesShown)) {
        // [operator 2026-10-20: "note there was no end-of-msg char"] Now
        // that a line grows in the window, the end-of-message mark is what
        // says it is FINISHED: a complete message ends with it, as a JS8
        // one does; an expired (partial) one does not.
        // [jttyappend] the line this message is shown on: its growing line,
        // else the previous message's line when the continuation rule gives
        // this piece to that message's sender, else a line of its own
        JttyProvisionalLine lineOf{offset, now, QString()};
        bool onEarlierLine = false;
        if (provisional) {
            lineOf = *provisional;
            onEarlierLine = true;
        } else if (jttyContinuationLine(offset, &lineOf)) {
            onEarlierLine = true;
        }
        QString const joined = jttyJoinedText(lineOf.prefix, text);
        QString const shown = u.terminal == JTTY::UPDATE_COMPLETE
                                  ? QStringLiteral("%1 %2 ").arg(joined, m_config.eot())
                                  : joined;
        // [jttyprogress] a line already growing in the window is finished
        // in place; otherwise the message is printed now, as before
        if (onEarlierLine &&
            rewriteRxLineText(lineOf.offset, lineOf.date, shown,
                              Varicode::JS8CallJTTY)) {
            if (provisional) provisionalUsed = true;
        } else {
            displayTextForFreq(shown, offset, now, false, true, true,
                               Varicode::JS8CallJTTY);
            lineOf = {offset, now, QString()};
        }
        // remembered for a continuation piece after it (one hour)
        for (auto it = m_jttyLineOfMessage.begin(); it != m_jttyLineOfMessage.end();) {
            if (now.toMSecsSinceEpoch() - it.key() > 3600 * 1000)
                it = m_jttyLineOfMessage.erase(it);
            else
                ++it;
        }
        m_jttyLineOfMessage.insert(now.toMSecsSinceEpoch(),
                                   {lineOf.offset, lineOf.date, joined});
    }

    if (u.terminal == JTTY::UPDATE_COMPLETE) {
        // The sender: WSJT-X's own spot rule (JttyReceiveResultController.cpp
        // at v3.3.0-beta1: first word CQ, DE or a standard callsign,
        // SECOND word a standard callsign = the sender) OR the JS8 form
        // "FROM: ..." (operator 2026-10-12: "K9AVT: WM8Q DN61" was
        // neither labelled nor mapped). The grid sits third in both;
        // never ourselves; mode "JTTY".
        bool ownForm = false;
        QString sender = jttyLineSender(text, &ownForm);
        // [audit D1, operator 2026-10-14] PSKReporter is told only of a
        // sender this message NAMES by a form (CQ FROM, TO FROM, TO DE
        // FROM, FROM:) -- never a sender borrowed from the line, the
        // operator's pick, or the bare second-callsign guess. The
        // display still uses all of them.
        bool const spotable = !sender.isEmpty() && ownForm;
        // [operator 2026-10-14] the bare guess is no sender until picked
        if (!ownForm) sender.clear();
        // [operator 2026-10-12, "I'm in a QSO with him"] A line with no
        // sender form still has a sender of record when the operator
        // assigned its offset by the pick: that assignment is the
        // operator's own attribution, and it carries to the line's
        // later messages (KM9R's free text on 14.090 never named him).
        // [operator 2026-10-13] ...and before that, the last parsed
        // sender earlier on this line: the JS8 continuation rule, the
        // SAME order displayBandActivity attributes a sender-less piece
        // (own sender, last parsed sender on the line, the pick). The
        // piece itself is already the bucket's last item; scan the ones
        // before it, newest first.
        // [operator 2026-10-15, K9AVT "TU 73" at 1313] The JTTY line's
        // continuation rule (a sender-less message borrows the line's
        // sender, or the pick) is JTTY MODE's. In JS8 mode JTTY is only a
        // speed, and JS8 never labels, maps or lists a station a frame
        // does not name: no borrowed sender there.
        if (sender.isEmpty() && jttyMode()) {
            auto const &line = m_jttyActivity.value(offset);
            if (!line.isEmpty()) sender = jttyLineSenders(line, offset).last();
        }
        if (!sender.isEmpty()) {
            QStringList const fields = text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            static QRegularExpression const gridRe(QStringLiteral("^[A-R]{2}[0-9]{2}([A-X]{2})?$"));
            // The grid is the word right after the sender ("CQ DX HK4L
            // FJ26", operator 2026-10-15), else the third word as before
            // ("K9AVT: WM8Q DN61", "CQ K9AVT DN61").
            QString grid;
            for (int i = 0; i + 1 < fields.size(); ++i) {
                if (jttyBareWord(fields.at(i).toUpper())
                        .compare(sender, Qt::CaseInsensitive) != 0)
                    continue;
                if (gridRe.match(fields.at(i + 1)).hasMatch()) grid = fields.at(i + 1);
                break;
            }
            if (grid.isEmpty() && fields.size() >= 3 && gridRe.match(fields.at(2)).hasMatch())
                grid = fields.at(2);
            // [operator 2026-10-12] "K9AVT:" IS the standard callsign
            // K9AVT in JS8 syntax; the upstream test only fails on the
            // raw token. Spotted like the WSJT-X forms.
            // [operator 2026-10-14] A JS8-form message ("K9AVT: ...") is
            // a JS8 station using JTTY as a SPEED: it is reported as JS8,
            // like every other speed -- "PSKR doesn't need to know
            // anything special". (It only reaches here in JS8 mode; JTTY
            // mode drops JS8-form lines above.) The command path's own
            // JS8 report of the same reception collapses into this one in
            // the reporter (one spot per call and band).
            // [operator 2026-10-14] The STATION is a JS8 station when the
            // message that names it is in the JS8 form -- this message,
            // or for a borrowed sender the line's message that named it.
            auto const isJs8Form = [](QString const &t) {
                return t.simplified().section(QLatin1Char(' '), 0, 0)
                           .endsWith(QLatin1Char(':'));
            };
            bool js8Station = isJs8Form(text);
            if (!js8Station && !ownForm) {
                for (auto const &it : m_jttyActivity.value(offset))
                    if (isJs8Form(it.text) &&
                        jttyLineSender(it.text).compare(sender, Qt::CaseInsensitive) == 0) {
                        js8Station = true;
                        break;
                    }
            }
            if (spotable)
                pskLogReport(js8Station ? QStringLiteral("JS8")
                                        : QStringLiteral("JTTY"),
                             static_cast<int>(dial), offset,
                             u.snr, sender, grid, now);
            // [operator 2026-10-12] "TO FROM GRID", "CQ FROM GRID" and
            // "FROM: ..." parse safely even when the band-activity line
            // cannot be labelled: the station goes on the Spots Map as
            // an on-air observation, the same two records a JS8 decode
            // makes (the station at its transmit frequency; me hearing
            // it at our SNR), tagged JTTY so the JTTY context draws it.
            // An empty grid falls back to the map's grid bank.
            // Addressed to me: "WM8Q N4NM EM64" (WSJT-X form, my call
            // first) or "N4NM: WM8Q ..." (JS8 form, my call after the
            // sender). Their report of my signal is a signed number word
            // ("+16", "-05") anywhere on the line.
            QString const mycall = m_config.my_callsign().trimmed();
            bool const toMe =
                fields.size() >= 2 &&
                (Radio::same_station(fields.at(0), mycall) ||
                 (fields.at(0).endsWith(QLatin1Char(':')) &&
                  Radio::same_station(fields.at(1), mycall)));
            int theirSnr = -99;
            if (toMe) {
                static QRegularExpression const snrRe(QStringLiteral("^[-+]\\d{1,2}$"));
                for (auto const &w : fields)
                    if (snrRe.match(w).hasMatch()) { theirSnr = w.toInt(); break; }
            }
            // [operator 2026-10-20: "drop the when-complete call sign
            // labeling for jtty mode"] In JTTY mode the label went on at
            // the second frame; a message labelled then is not labelled
            // again. A one-frame message has no second frame, so it is
            // still labelled here (it would never be otherwise).
            bool const labelNow = !(jttyMode() && growing.labeled);
            qWarning() << "[JTTYLABEL] complete id" << u.messageId << sender
                       << "at" << offset << "label=" << labelNow
                       << "grownLabeled=" << growing.labeled
                       << "grown=" << growing.placed.isValid();
            jttyNoteStation(sender, grid, offset, u.snr, dial, toMe, theirSnr,
                            /*label=*/labelNow, js8Station);
            if (m_wsjtxMessageMapper && m_config.wsjtx_protocol_enabled())
                m_wsjtxMessageMapper->sendDecode(
                    true, now.time(), u.snr, 0.0f, static_cast<quint32>(offset),
                    QStringLiteral("JTTY"), text, false, QString());
        }
    }

    // ("queued" was decided before the conversation print above)

    // [operator 2026-10-12] A received JTTY line that names my station
    // rings the existing "Directed Message Received" notification --
    // same key, same Notifications settings, no new one. A line queued
    // as a JS8 command is left to the command path, which notifies
    // itself, so a line rings once. Own transmissions never reach the
    // receiver (JTTY.TXT shows them as Transmitting only).
    if (!queued && namesMe) {
        qCWarning(mainwindow_js8) << "[JTTY] line names my station:" << text;
        tryNotify(QStringLiteral("directed"), Varicode::JS8CallJTTY);
        // (the "my call" highlight was set before the row was drawn)
    }

    // [operator 2026-10-13] The station monitors, back in JTTY mode:
    // every line reaches them with its PARTIES -- the attributed sender
    // (own, inherited on the line, or the pick) and the addressee by
    // the sender rule's counterpart. A line queued as a JS8 command is
    // fed by the command path, so it is not fed twice. Monitors admit
    // by parties, so an offset drifting with the 10 Hz join is harmless.
    if (!queued && !m_stationMonitors.isEmpty()) {
        auto const &line = m_jttyActivity.value(offset);
        QString const from = line.isEmpty() ? QString()
                                            : jttyLineSenders(line, offset, true).last(); // [jttycont]
        QString const to = line.isEmpty() ? QString() : jttyLineAddressees(line).last();
        qCWarning(mainwindow_js8) << "[JTTY] parties from=" << from
                                  << "to=" << to << "text=" << text;
        feedStationMonitors(from, to, QString(), text, offset, now,
                            Varicode::JS8CallJTTY);
    }
}

// My station as any WORD of the line (base-call compare, trailing
// punctuation stripped): the notification filter and the conversation
// window's "addressed to me" test, one authority.
static QString jttyBareWord(QString w); // defined with the sender rules
bool UI_Constructor::jttyLineNamesMe(QString const &text) const {
    static QRegularExpression const ws(QStringLiteral("\\s+"));
    QString const mycall = m_config.my_callsign().trimmed();
    for (QString const &w : text.split(ws, Qt::SkipEmptyParts)) {
        if (Radio::same_station(jttyBareWord(w), mycall)) return true;
    }
    return false;
}

// The receive-side counterpart of buildJttyFrames' prefix rule. The
// parser is the one the Send button uses to recognise a directed
// command (Varicode::packDirectedMessage): known command, valid TO.
// Plain text, and directed text without a command, is display only.
bool UI_Constructor::queueJttyCommand(QString const &text, int snr,
                                      int offset, std::int64_t dial,
                                      QDateTime const &now) {
    QString const t = text.trimmed();
    int const colon = t.indexOf(QLatin1Char(':'));
    if (colon <= 0) return false;
    // [operator 2026-10-12] On a JTTY frequency we are guests: JS8-form
    // commands are displayed, never answered ("improper"). List the
    // frequency as ALL or JS8 to get JS8 behaviour there.
    // [operator 2026-10-12] ... and in JTTY MODE anywhere: JS8 command
    // processing belongs to JS8 mode only.
    if (jttyMode()) {
        qCWarning(mainwindow_js8) << "[JTTY] command not processed in"
                                     " JTTY mode:" << t;
        return false;
    }
    QString const from = t.left(colon).trimmed();
    if (!Varicode::isValidCallsign(from, nullptr)) return false;
    QString rest = t.mid(colon + 1).trimmed();
    // [operator 2026-10-12] The JTTY alphabet has no '@': the packer
    // sends every unrepresentable character as '#' (WSJT-X does the
    // same), so "@ALLCALL" arrives as "#ALLCALL". In the addressee
    // position '#' has no other meaning; read it as the group marker.
    if (rest.startsWith(QLatin1Char('#')))
        rest[0] = QLatin1Char('@');

    QString to, cmd, num;
    bool toCompound = false;
    int consumed = 0;
    QString const frame = Varicode::packDirectedMessage(
        rest, from, &to, &toCompound, &cmd, &num, &consumed);
    if (frame.isEmpty() || cmd.isEmpty()) return false;

    CommandDetail cd = {};
    cd.isCompound = false;
    cd.isBuffered = false;
    cd.from = from;
    cd.to = to;
    cd.cmd = cmd;
    cd.dial = static_cast<int>(dial);
    cd.offset = offset;
    cd.utcTimestamp = now;
    cd.snr = snr;
    cd.bits = Varicode::JS8CallFirst | Varicode::JS8CallLast; // whole message
    cd.text = rest.mid(consumed).trimmed();
    cd.extra = num.trimmed();
    cd.tdrift = 0.0f;
    cd.submode = Varicode::JS8CallJTTY;
    cd.absPos = 0;
    qCWarning(mainwindow_js8) << "[JTTY] command queued from" << from
                              << "to" << to << "cmd" << cmd << "extra"
                              << cd.extra << "text" << cd.text;
    m_rxCommandQueue.append(cd);
    processCommandActivity();
    return true;
}

// JTTY.TXT: its own file, so ALL.TXT keeps the exact shape third-party
// parsers expect. Header as ALL.TXT's, on a new file or a new UTC date.
void UI_Constructor::writeJttyTxt(QStringView line, std::int64_t lineDial) {
    if (!m_config.write_logs()) return;
    QFile f{m_config.writeable_data_dir().absoluteFilePath(QStringLiteral("JTTY.TXT"))};
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Append)) {
        qCWarning(mainwindow_js8) << "[JTTY] cannot open" << f.fileName()
                                  << "for append:" << f.errorString();
        return;
    }
    QTextStream out(&f);
    QDate const utcDate = DriftingDateTime::currentDateTimeUtc().date();
    // [audit M12, 2026-10-14] ...and on every DIAL change, as ALL.TXT
    // does: the frequency line is the only dial a JTTY.TXT line has, so
    // a reader (the station-monitor backfill) must find the one that
    // applies above every line. The operating dial, the one each decode
    // is stamped with.
    Radio::Frequency const dialNow =
        lineDial > 0 ? static_cast<Radio::Frequency>(lineDial) : operatingDial();
    if (f.size() == 0 || utcDate != m_lastJttyTxtHeaderDate ||
        dialNow != m_lastJttyTxtHeaderDial) {
        out << DriftingDateTime::currentDateTimeUtc().toString(
                   QStringLiteral("yyyy-MM-dd hh:mm:ss"))
            << "  " << qSetRealNumberPrecision(12) << (dialNow / 1.e6)
            << " MHz  JTTY" << Qt::endl;
        m_lastJttyTxtHeaderDate = utcDate;
        m_lastJttyTxtHeaderDial = dialNow;
    }
    out << line << Qt::endl;
}
// The JTTY counterpart of Varicode::buildMessageFrames: no varicode, no
// checksum, no compound frames. Interlocks are the ordinary send path's
// (idle watchdog, ensureCreateMessageReady, Halt, modulator-idle guard,
// duration-scaled safety cap); the ARQ intercept is never reached.
QList<QPair<QString, int>> UI_Constructor::buildJttyFrames(QString const &text,
                                                           bool forceData,
                                                           bool *pDisableTypeahead,
                                                           QString *pDirCmd,
                                                           bool quiet) {
    QList<QPair<QString, int>> out;
    if (pDirCmd) pDirCmd->clear();
    QString body = text.trimmed();
    if (body.isEmpty()) return out;

    // [audit T2/T3, operator 2026-10-14: "why would that be different for
    // other speeds? fix"] In JS8 mode the addressing is the JS8 builder's,
    // the one authority every other speed uses: identification of
    // unaddressed text (ALLOW_FORCE_IDENTIFY), the selected call only
    // when the line does not already open with it, @ALLCALL, CQ, HB or
    // another call, a directed command's "MYCALL:". The JS8 frames are
    // built as at Normal speed and rendered as a JS8 receiver shows
    // them -- the same rendering our own conversation window uses -- and
    // that text is what goes out in JTTY. The checksum a checksummed
    // command carries is dropped: the JTTY receive path does not verify
    // one, and it would reach the receiver as body text.
    // [operator 2026-10-12] In JTTY MODE the text goes as typed: the
    // address there is "<CALL> <MYCALL>", placed by the Directed-to
    // button, never the JS8 "MYCALL:" form.
    if (!jttyMode()) {
        Varicode::MessageInfo info;
        auto const frames = Varicode::buildMessageFrames(
            m_config.my_callsign(), m_config.my_grid().left(4),
            callsignSelected(), body, !m_config.avoid_forced_identify(),
            forceData, Varicode::JS8CallNormal, &info);
        QString rendered;
        for (auto const &f : frames)
            rendered += DecodedText(f.first, f.second, Varicode::JS8CallNormal)
                            .message();
        rendered = Varicode::rstrip(rendered);
        int const tail = info.checksumSize == 32 ? 6
                       : info.checksumSize == 16 ? 3 : 0;
        if (tail > 0 && rendered.length() > tail + 1 &&
            rendered.at(rendered.length() - tail - 1) == QLatin1Char(' '))
            rendered = rendered.left(rendered.length() - tail - 1);
        if (pDisableTypeahead)
            *pDisableTypeahead = !info.dirCmd.isEmpty() &&
                                 Varicode::isCommandChecksumed(info.dirCmd);
        if (pDirCmd) *pDirCmd = info.dirCmd;
        if (!rendered.trimmed().isEmpty()) body = rendered;
    }

    // [audit T6, operator 2026-10-14: "mask off non-ascii, just like JS8
    // mode"] Only printable ASCII reaches the JTTY packer: compatibility
    // decomposition first (an accented capital keeps its base letter),
    // then everything outside 32..126 is dropped, as the outgoing box
    // drops it. The codec pads and truncates in BYTES, so a multi-byte
    // character inside an 80-character piece used to push its last
    // characters off the air.
    {
        QString masked;
        masked.reserve(body.size());
        for (QChar const c : body.normalized(QString::NormalizationForm_KD)) {
            ushort const u = c.unicode();
            if (u >= 32 && u <= 126)
                masked += c;
            else if (c.isSpace())
                masked += QLatin1Char(' ');
        }
        body = masked;
    }

    // [operator 2026-10-14] NO limit on the total, in JTTY mode and in
    // JS8 mode at JTTY speed: text over JTTY::MESSAGE_CHARS (the
    // protocol's size of ONE message) is cut at word boundaries into
    // successive messages. A continuation piece names no sender; the
    // receive side attributes it from its line. normalizeJttyMessage
    // truncates at 80, so it runs per piece.
    QString remaining = body.toUpper().simplified();
    while (!remaining.isEmpty()) {
        QString piece = remaining;
        if (piece.length() > JTTY::MESSAGE_CHARS) {
            int cut = piece.lastIndexOf(QLatin1Char(' '), JTTY::MESSAGE_CHARS);
            if (cut <= 0) cut = JTTY::MESSAGE_CHARS;
            piece = remaining.left(cut);
        }
        remaining = remaining.mid(piece.length()).trimmed();
        QString const folded = QString::fromStdString(
            JTTY::normalizeJttyMessage(piece.toStdString())).trimmed();
        if (folded.isEmpty()) continue;
        int const bits = (out.isEmpty() ? Varicode::JS8CallFirst : 0) |
                         (remaining.isEmpty() ? Varicode::JS8CallLast : 0);
        // [operator 2026-10-13, sender's window "PQRSTUVWXY"] A piece
        // carries its own separator, as a JS8 frame does: the cut at a
        // word boundary dropped the space, and every text consumer
        // joins pieces with nothing between (conversation window,
        // m_totalTxMessage, band-activity row). The air is unaffected:
        // the TX path trims before packing.
        out.append({remaining.isEmpty() ? folded : folded + QLatin1Char(' '), bits});
    }
    if (!quiet)
        qCWarning(mainwindow_js8) << "[JTTY-TX] queued" << out.size()
                                  << "message(s) for:" << body;
    return out;
}

// [operator 2026-10-15, K9AVT's MSG: 58 of its characters stored] At JTTY
// speed in JS8 mode text longer than one JTTY message goes out as several;
// a MSG / MSG TO: is a command, and the receiver acts on -- and stores --
// only the message that carries it (the rest arrive as plain text, and our
// own ACK went out on top of them). So the whole line must fit one.
// ONE dry run of the JTTY builder: how many JTTY messages the text needs,
// and (JS8 mode) the directed command it carries. The operator's send
// check below and the API (TX.SEND_MESSAGE) both read it.
int UI_Constructor::jttyMessagesFor(QString const &text, QString *pDirCmd) {
    return buildJttyFrames(replaceMacros(text, buildMacroValues(), false),
                           false, nullptr, pDirCmd, /*quiet=*/true)
        .size();
}

// A MSG / MSG TO: at JTTY speed in JS8 mode that needs more than one JTTY
// message (the receiver stores only the message carrying the command).
bool UI_Constructor::jttyMsgTooLong(QString const &text, int *pieces) {
    if (m_nSubMode != Varicode::JS8CallJTTY || jttyMode()) return false;
    QString cmd;
    int const n = jttyMessagesFor(text, &cmd);
    if (pieces) *pieces = n;
    bool const msgCmd = cmd == QStringLiteral(" MSG") ||
                        cmd == QStringLiteral(" MSG TO:");
    return msgCmd && n > 1;
}

bool UI_Constructor::ensureFitsJttySpeed(QString const &text) {
    int pieces = 0;
    if (!jttyMsgTooLong(text, &pieces)) return true;
    qWarning() << "[JTTY-TX] refused: a MSG needs" << pieces
               << "JTTY messages, one is the limit";
    JS8MessageBox::warning_message(this, tr("JTTY speed"),
                                   tr("Message is too long for JTTY speed."));
    return false;
}
bool UI_Constructor::jttyPlaceMacro(QString const &payload) {
    if (!jttyMode()) return false;
    QString const call = callsignSelected();
    QString const address =
        call.isEmpty() ? QString()
                       : QStringLiteral("%1 %2").arg(call, m_config.my_callsign());
    QString const box = ui->extFreeTextMsgEdit->toPlainText();
    bool const present = jttyStartsWithAddress(box, address);
    // [TODO #314, operator 2026-10-21] a CQ is never addressed
    bool const cq = payload.simplified().section(QLatin1Char(' '), 0, 0)
                        .compare(QStringLiteral("CQ"), Qt::CaseInsensitive) == 0;
    QString text;
    if (present && !cq) {
        text = box;
        if (!text.isEmpty() && !text.endsWith(QLatin1Char(' ')))
            text += QLatin1Char(' ');
        text += payload;
    } else if (ui->queryButton->isChecked() && !cq && !address.isEmpty() &&
               !jttyStartsWithAddress(payload, address)) {
        // [TODO #314] latched: the address even when the box was emptied
        text = QStringLiteral("%1 %2").arg(address, payload);
    } else {
        // [operator 2026-10-12] the bare payload: the operator may want
        // to skip the address altogether.
        text = payload;
    }
    addMessageText(text, /*clear=*/true);
    if (m_config.transmit_directed())
        toggleTx(true);
    return true;
}

// [operator 2026-10-13, "KI7URZ N7GCR: K9AVT ABCDE"] A JTTY operator
// types punctuation after a callsign because the keyboard lets them;
// every callsign-shape test reads the word with its trailing
// punctuation removed ('/' is part of a call). The ONE exception is a
// colon on the FIRST word: that is the JS8 "FROM:" form, which a
// directed JS8 message always starts with, and jttySpotSender leaves
// it to the colon rule.
static QString jttyBareWord(QString w) {
    while (!w.isEmpty() &&
           !(w.back().isLetterOrNumber() || w.back() == QLatin1Char('/')))
        w.chop(1);
    return w;
}

// [operator 2026-10-13, "15W is not a call sign" at 1883] A plain word
// is a callsign for the JTTY rules only by WSJT-X's own standard-call
// test (a letter in the prefix, a digit, a letter suffix), which the
// loose JS8 shape test does not require. A compound call ('/') keeps
// the JS8 test, since the standard test refuses every slash. The JS8
// "FROM:" form is not routed here: that sender was validated by a
// JS8Call program.
static bool jttyCallShaped(QString const &w) {
    if (w.length() < 3 || w.length() > 15) return false;
    if (w.contains(QLatin1Char('/')))
        return Varicode::isValidCallsign(w, nullptr);
    return JTTY::standardCall(w.toStdString());
}

QString UI_Constructor::jttySpotSender(QString const &text) const {
    QStringList const fields = text.simplified().toUpper().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (fields.size() < 2) return QString();
    if (fields.at(0).endsWith(QLatin1Char(':'))) return QString(); // JS8 form
    QString const first = jttyBareWord(fields.at(0)),
                  sender = jttyBareWord(fields.at(1));
    bool const structured =
        (first == QStringLiteral("CQ") || first == QStringLiteral("DE") ||
         JTTY::standardCall(first.toStdString())) &&
        JTTY::standardCall(sender.toStdString());
    if (!structured) return QString();
    if (sender.compare(m_config.my_callsign(), Qt::CaseInsensitive) == 0) return QString();
    return sender;
}

QString UI_Constructor::jttyLineSender(QString const &text, bool *fromForm) const {
    if (fromForm) *fromForm = true; // every rule but the last is a form
    QString const spot = jttySpotSender(text);
    if (!spot.isEmpty()) return spot;
    // [operator 2026-10-12] "K9AVT: WM8Q DN61" (JS8 form, a JS8 station
    // in JTTY speed) names its sender before the colon.
    QStringList const words = text.simplified().toUpper().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.isEmpty()) return QString();
    QString const first = words.first();
    if (first.endsWith(QLatin1Char(':'))) {
        QString const from = first.chopped(1);
        if (from.length() < 3 || !Varicode::isValidCallsign(from, nullptr)) return QString();
        if (from.compare(m_config.my_callsign(), Qt::CaseInsensitive) == 0) return QString();
        return from;
    }
    // [operator 2026-10-15, "CQ DX HK4L FJ26"] CQ with ONE word that is
    // not a callsign before the caller -- CQ DX, CQ NA, CQ POTA, CQ CQ --
    // names the sender as surely as "CQ <call>" does.
    if (words.size() >= 3 && jttyBareWord(words.at(0)) == QStringLiteral("CQ") &&
        !jttyCallShaped(jttyBareWord(words.at(1)))) {
        QString const w = jttyBareWord(words.at(2));
        if (jttyCallShaped(w) &&
            w.compare(m_config.my_callsign(), Qt::CaseInsensitive) != 0)
            return w;
    }
    // "... DE X": the RTTY habit names the sender after DE ("599 WHO DE
    // W5NM", 2026-10-12). A line with no sender form at all -- "K6KH
    // 599 001", "W5NM DM62" -- names its ADDRESSEE first by the WSJT-X
    // convention, so it yields nothing here.
    for (int i = 1; i < words.size(); ++i) {
        if (jttyBareWord(words.at(i - 1)) != QStringLiteral("DE")) continue;
        QString const w = jttyBareWord(words.at(i));
        if (jttyCallShaped(w) &&
            w.compare(m_config.my_callsign(), Qt::CaseInsensitive) != 0)
            return w;
    }
    // [operator 2026-10-12] "TO FROM" generalised: the SECOND
    // callsign-shaped word on the line, wherever it falls, is the
    // sender ("K6KH W5NM", "WB5HJV W5NM 73 TU"); grids never count.
    // Me as the second call is my own address form -- no sender.
    static QRegularExpression const gridRe(QStringLiteral("^[A-R]{2}[0-9]{2}([A-X]{2})?$"));
    QStringList calls;
    for (QString const &raw : words) {
        QString const w = jttyBareWord(raw);
        if (gridRe.match(w).hasMatch() || !jttyCallShaped(w))
            continue;
        calls.append(w);
        if (calls.size() == 2) break;
    }
    if (fromForm) *fromForm = false;
    if (calls.size() == 2 &&
        calls.at(1).compare(m_config.my_callsign(), Qt::CaseInsensitive) != 0)
        return calls.at(1);
    return QString();
}

// [audit T5, operator 2026-10-14, DK6LF at 1783 Hz] The station's OWN
// signal report: the SNR of the newest band-activity message CREDITED to
// the call (the one sender authority, so never a line that merely
// mentions it), complete or partial -- DK6LF's two receptions were both
// "expired" (cut short), the JTTY call list takes only complete ones,
// and the SNR button found nothing while REPLY worked. The call list's
// SNR is the fallback.
bool UI_Constructor::jttyStationSnr(QString const &call, int *snr) const {
    QDateTime newest;
    bool found = false;
    for (auto it = m_jttyActivity.constBegin(); it != m_jttyActivity.constEnd(); ++it) {
        QStringList const senders = jttyLineSenders(it.value(), it.key());
        for (int i = 0; i < it.value().size(); ++i) {
            auto const &d = it.value().at(i);
            if (senders.at(i).compare(call, Qt::CaseInsensitive) != 0) continue;
            if (!found || d.utcTimestamp > newest) {
                newest = d.utcTimestamp;
                *snr = d.snr;
                found = true;
            }
        }
    }
    if (!found && m_jttyCallActivity.contains(call) &&
        m_jttyCallActivity.value(call).snr > -31) {
        *snr = m_jttyCallActivity.value(call).snr;
        found = true;
    }
    return found;
}

// [jttyappend, operator 2026-10-27] The newest item on line `offset` is a
// piece the continuation rule gives to the previous item's sender (no
// sender form of its own, started within kJttyContinuationSecs of the
// previous message's end, and attributed the same sender) AND that
// previous message's conversation line is known: return that line.
bool UI_Constructor::jttyContinuationLine(int offset, JttyProvisionalLine *out) const {
    auto const &line = m_jttyActivity.value(offset);
    if (line.size() < 2) return false;
    ActivityDetail const &cur = line.last();
    ActivityDetail const &prev = line.at(line.size() - 2);
    bool ownForm = false;
    QString const own = jttyLineSender(cur.text, &ownForm);
    if (ownForm && !own.isEmpty()) return false;       // names its sender: its own line
    if (!cur.startUtc.isValid() ||
        prev.utcTimestamp.secsTo(cur.startUtc) > kJttyContinuationSecs)
        return false;
    QStringList const senders = jttyLineSenders(line, offset, true);
    if (senders.size() != line.size()) return false;
    QString const s = senders.last();
    if (s.isEmpty() ||
        s.compare(senders.at(senders.size() - 2), Qt::CaseInsensitive) != 0)
        return false;
    auto const it = m_jttyLineOfMessage.constFind(prev.utcTimestamp.toMSecsSinceEpoch());
    if (it == m_jttyLineOfMessage.constEnd()) return false;
    *out = *it;
    return true;
}

QString UI_Constructor::jttyJoinedText(QString const &prefix, QString const &text) {
    return prefix.isEmpty() ? text : prefix + QLatin1Char(' ') + text;
}

QStringList UI_Constructor::jttyLineSenders(QList<ActivityDetail> const &line,
                                            int lineKey,
                                            bool continuation) const {
    // [audit D1, operator 2026-10-14 "agreed on all 3 points"] A message
    // that names no sender borrows one from its line only from a message
    // within kOrphanSenderMaxAgeSecs of it -- JS8's own limit for its
    // nearest-station fallback. Before, a line never forgot: a
    // stranger's "TNX FER QSO 73" three hours after K9AVT's CQ at the
    // same frequency was K9AVT's. The operator's pick is not a guess
    // and has no limit.
    // [operator 2026-10-14, "K1JT OK N7GCR OK TOO"] Only a sender FORM
    // names a message's sender here. The bare second-callsign guess is
    // not a sender until the operator confirms it by the pick: it only
    // leads the pick menu (jttyCallsOnLine).
    QStringList own;
    own.reserve(line.size());
    for (auto const &it : line) {
        bool form = false;
        QString const s = jttyLineSender(it.text, &form);
        own.append(form ? s : QString());
    }
    auto const withinLimit = [](ActivityDetail const &a, ActivityDetail const &b) {
        return qAbs(a.utcTimestamp.secsTo(b.utcTimestamp)) <=
               kOrphanSenderMaxAgeSecs;
    };
    // [jttycont, operator 2026-10-20] The continuation test: the message
    // STARTED within kJttyContinuationSecs of the end of the message just
    // before it on the line, which itself has a sender (own or carried).
    // A message without a known start (none recorded) does not continue.
    auto const continues = [](ActivityDetail const &prev, ActivityDetail const &cur) {
        if (!cur.startUtc.isValid()) return false;
        return prev.utcTimestamp.secsTo(cur.startUtc) <= kJttyContinuationSecs;
    };
    QStringList out;
    out.reserve(line.size());
    int lastIdx = -1;
    for (int i = 0; i < line.size(); ++i) {
        if (!own.at(i).isEmpty()) {
            lastIdx = i;
            out.append(own.at(i));
        } else if (continuation) {
            out.append(i > 0 && !out.at(i - 1).isEmpty() &&
                               continues(line.at(i - 1), line.at(i))
                           ? out.at(i - 1)
                           : QString());
        } else if (lastIdx >= 0 && withinLimit(line.at(lastIdx), line.at(i))) {
            out.append(own.at(lastIdx));
        } else {
            out.append(QString());
        }
    }
    // the operator's pick for the line, where no earlier sender applies.
    // [audit M6, operator 2026-10-14] The pick is filed under the LINE
    // (its key) and covers every message on it, whatever Hz each one
    // arrived at -- it was looked up by each message's own offset, so a
    // drifting line kept only the messages at the exact Hz clicked.
    QString const pick = lineKey >= 0 ? m_jttyRowCall.value(lineKey) : QString();
    for (int i = 0; i < line.size(); ++i)
        if (out.at(i).isEmpty())
            out[i] = pick;
    // [operator 2026-10-14, 1385 Hz "WM8Q 599 013" then "DE K4JAT K"]
    // A sender-less piece BEFORE any sender on its line takes the next
    // sender the line names -- the JTTY counterpart of JS8's
    // nearest-station fallback -- under the same time limit. The pick
    // above still wins where it was made.
    // [jttycont] Under the continuation rule, only from the piece that
    // starts within kJttyContinuationSecs of this one's end, chained.
    if (continuation) {
        QString next;
        for (int i = line.size() - 1; i >= 0; --i) {
            if (!own.at(i).isEmpty()) { next = own.at(i); continue; }
            if (next.isEmpty() || !continues(line.at(i), line.at(i + 1))) {
                next.clear();
                continue;
            }
            if (out.at(i).isEmpty()) out[i] = next;
        }
        return out;
    }
    int nextIdx = -1;
    for (int i = line.size() - 1; i >= 0; --i) {
        if (!own.at(i).isEmpty()) { nextIdx = i; continue; }
        if (out.at(i).isEmpty() && nextIdx >= 0 &&
            withinLimit(line.at(i), line.at(nextIdx)))
            out[i] = own.at(nextIdx);
    }
    return out;
}

QString UI_Constructor::jttyLineAddressee(QString const &text) const {
    QStringList const words = text.simplified().toUpper().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.isEmpty()) return QString();
    QString const first = words.first();
    // JS8 form "FROM: TO ...": the word after the colon, a call or a
    // group ('#' is the JTTY alphabet's '@', see queueJttyCommand)
    if (first.endsWith(QLatin1Char(':'))) {
        if (words.size() < 2) return QString();
        QString to = jttyBareWord(words.at(1));
        if (to.startsWith(QLatin1Char('#'))) to[0] = QLatin1Char('@');
        if (to.startsWith(QLatin1Char('@'))) return to;
        return Varicode::isValidCallsign(to, nullptr) ? to : QString();
    }
    QString const bare = jttyBareWord(first);
    if (bare == QStringLiteral("CQ") || bare == QStringLiteral("DE"))
        return QString();
    if (!jttyCallShaped(bare)) return QString();
    // "TO FROM ...", "TO DE FROM ...", "TO 599 001": the first word,
    // unless it is the sender itself ("FROM: ..." was handled above)
    QString const sender = jttyLineSender(text);
    if (!sender.isEmpty() && bare.compare(sender, Qt::CaseInsensitive) == 0)
        return QString();
    return bare;
}

QStringList UI_Constructor::jttyLineAddressees(QList<ActivityDetail> const &line) const {
    QStringList out;
    QString last;
    for (auto const &it : line) {
        QString const to = jttyLineAddressee(it.text);
        bool form = false; // the bare guess names no sender (jttyLineSenders)
        bool const ownSender = !jttyLineSender(it.text, &form).isEmpty() && form;
        // a message with its own sender starts fresh; a sender-less
        // piece continues the previous message, addressee included
        if (!to.isEmpty()) last = to;
        else if (ownSender) last.clear();
        out.append(!to.isEmpty() ? to : last);
    }
    return out;
}

void UI_Constructor::jttyBackfillMonitor(StationMonitorWindow *w) const {
    QList<StationMonitorWindow::Historic> out;
    QFile f{m_config.writeable_data_dir().absoluteFilePath(QStringLiteral("JTTY.TXT"))};
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        w->runBackfill(out);
        return;
    }
    // [audit M12, operator 2026-10-14] The history must read like the live
    // feed: only lines heard on the CURRENT dial (the frequency line above
    // each line is its dial -- written on every dial change, as ALL.TXT
    // does), no JS8-form lines (live JTTY mode drops them), the live
    // line-join rule, and no live pick on hours-old lines.
    Radio::Frequency const dialNow =
        const_cast<UI_Constructor *>(this)->operatingDial();
    static QRegularExpression const hdrRe{QStringLiteral(
        R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\s+([0-9.]+) MHz\s+JTTY\s*$)")};
    auto const headerDial = [](QString const &l, Radio::Frequency *fr) {
        auto const m = hdrRe.match(l);
        if (!m.hasMatch()) return false;
        *fr = static_cast<Radio::Frequency>(std::llround(m.captured(1).toDouble() * 1e6));
        return true;
    };
    Radio::Frequency curDial = 0; // 0 = no frequency line seen
    // the tail only: a mebibyte is far more than six hours of JTTY
    constexpr qint64 kTail = 1 << 20;
    if (f.size() > kTail) {
        qint64 const start = f.size() - kTail;
        // the frequency line in force where the tail begins: search back
        qint64 pos = start;
        QByteArray carry; // a line split by the chunk boundary
        while (pos > 0 && curDial == 0) {
            qint64 const from = qMax<qint64>(0, pos - (1 << 16));
            f.seek(from);
            QByteArray const chunk = f.read(pos - from) + carry;
            QList<QByteArray> parts = chunk.split('\n');
            carry = (from > 0) ? parts.takeFirst() : QByteArray();
            for (int i = parts.size() - 1; i >= 0 && curDial == 0; --i) {
                Radio::Frequency fr = 0;
                if (headerDial(QString::fromUtf8(parts.at(i)).trimmed(), &fr))
                    curDial = fr;
            }
            pos = from;
        }
        f.seek(start);
        f.readLine(); // the cut line
    }
    QDateTime const cutoff =
        DriftingDateTime::currentDateTimeUtc().addSecs(-6 * 3600);
    auto const js8Form = [](QString const &t) {
        return t.simplified().section(QLatin1Char(' '), 0, 0)
                   .endsWith(QLatin1Char(':'));
    };
    auto const onThisDial = [&]() { return curDial == 0 || curDial == dialNow; };
    // "yyyy-MM-dd hh:mm:ss SNR OFFSET status  TEXT" (processJttyUpdate)
    static QRegularExpression const rxRe{QStringLiteral(
        R"(^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})\s+(-?\d+)\s+(\d+)\s+(complete|expired|ended)\s+(.*)$)")};
    // "yyyy-MM-dd hh:mm:ss  Transmitting OFFSET  TEXT" (logTransmitEntry)
    static QRegularExpression const txRe{QStringLiteral(
        R"(^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})\s+Transmitting\s+(\d+)\s+(.*)$)")};
    auto const stamp = [](QString const &s) {
        QDateTime const d = QDateTime::fromString(s, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        return d.isValid() ? QDateTime(d.date(), d.time(), QTimeZone::utc()) : QDateTime();
    };
    BandActivity lines; // the 10 Hz lines, built as the live map builds them
    QString const mycall = m_config.my_callsign();
    QString lastTxStamp, lastTxOffset, lastTxText; // #306
    while (!f.atEnd()) {
        QString const line = QString::fromUtf8(f.readLine()).trimmed();
        {
            Radio::Frequency fr = 0;
            if (headerDial(line, &fr)) { curDial = fr; continue; }
        }
        auto m = rxRe.match(line);
        if (m.hasMatch()) {
            QDateTime const utc = stamp(m.captured(1));
            if (!utc.isValid() || utc < cutoff || !onThisDial() ||
                js8Form(m.captured(5)))
                continue;
            int const offset = m.captured(3).toInt();
            // [operator 2026-10-22] older lines were logged with WSJT-X's
            // filler still in; a line that was only filler is skipped
            QString const clean = jttyStripFiller(m.captured(5));
            if (clean.isEmpty()) continue;
            ActivityDetail d = {};
            d.bits = Varicode::JS8CallFirst | Varicode::JS8CallLast;
            d.offset = offset;
            d.text = clean + QLatin1Char(' ');
            d.utcTimestamp = utc;
            // [jttycont] JTTY.TXT keeps no frame count: the start is
            // ESTIMATED from the text at five characters per frame (TEXT5;
            // a packed callsign is denser, so this errs early = stricter).
            d.startUtc = utc.addMSecs(
                -qMax<qint64>(1, (m.captured(5).size() + 4) / 5) * 1888);
            d.snr = m.captured(2).toInt();
            d.submode = Varicode::JS8CallJTTY;
            jttyJoinLines(lines, offset); // the live rule
            lines[offset].append(d);
            continue;
        }
        m = txRe.match(line);
        if (m.hasMatch()) {
            QDateTime const utc = stamp(m.captured(1));
            QString const text = m.captured(3);
            if (!utc.isValid() || utc < cutoff || !onThisDial() || js8Form(text))
                continue;
            // [TODO #306, operator 2026-10-18] JTTY.TXT written before #304
            // carries each transmission twice in the same second: the same
            // second, offset and text is one transmission. (A deliberate
            // repeat is a later second.)
            if (line.section(QLatin1Char(' '), 0, 1) == lastTxStamp &&
                m.captured(2) == lastTxOffset && text == lastTxText)
                continue;
            lastTxStamp = line.section(QLatin1Char(' '), 0, 1);
            lastTxOffset = m.captured(2);
            lastTxText = text;
            out.append({utc, mycall, jttyLineAddressee(text), text,
                        m.captured(2).toInt(), Varicode::JS8CallJTTY});
        }
    }
    for (auto it = lines.constBegin(); it != lines.constEnd(); ++it) {
        QStringList const from = jttyLineSenders(it.value(), -1, true); // [jttycont]
        QStringList const to = jttyLineAddressees(it.value());
        for (int i = 0; i < it.value().size(); ++i) {
            auto const &d = it.value().at(i);
            out.append({d.utcTimestamp, from.at(i), to.at(i),
                        Varicode::rstrip(d.text), d.offset,
                        Varicode::JS8CallJTTY});
        }
    }
    qCWarning(mainwindow_js8) << "[JTTY] monitor backfill from JTTY.TXT:"
                              << out.size() << "lines for" << w->windowTitle();
    w->runBackfill(out);
}

QStringList UI_Constructor::jttyCallsOnLine(QString const &rowText,
                                            bool *obvious) const {
    static QRegularExpression const ws(QStringLiteral("\\s+"));
    // [operator 2026-10-12] A grid is never a callsign candidate ("CQ
    // NA5M EM11" offered EM11): JS8's loose callsign shape admits it.
    static QRegularExpression const grid(
        QStringLiteral("^[A-R]{2}[0-9]{2}([A-X]{2})?$"));
    QStringList const words = rowText.toUpper().split(ws, Qt::SkipEmptyParts);
    QString const mycall = m_config.my_callsign().toUpper();
    // Their sender rule first (second word), then calls after "DE", then
    // the rest.
    QStringList afterDe, others;
    bool fromForm = false;
    QString const sender = jttyLineSender(rowText, &fromForm);
    // [operator 2026-10-13] the bare second-call sender is a GUESS for
    // the pick: it leads the menu but does not make the line obvious
    bool formSender = !sender.isEmpty() && fromForm;
    if (!sender.isEmpty()) afterDe.append(sender);
    for (int i = 0; i < words.size(); ++i) {
        QString const w = jttyBareWord(words.at(i));
        if (w == mycall || grid.match(w).hasMatch() || !jttyCallShaped(w))
            continue;
        if (afterDe.contains(w) || others.contains(w)) continue;
        if (i > 0 && words.at(i - 1) == QStringLiteral("DE")) {
            afterDe.append(w);
            formSender = true;
        } else {
            others.append(w);
        }
    }
    // [operator 2026-10-12] The sender is OBVIOUS when exactly one call
    // is named by the WSJT-X sender rule or follows "DE" ("TO DE FROM",
    // "CQ FROM GRID", "DE FROM"): it is used without a menu.
    // Obvious = exactly one FORM sender. A bare second-call guess ("N7GCR
    // DF K1JT", a garbled DE) leads the list but gets a menu.
    if (obvious) *obvious = afterDe.size() == 1 && formSender;
    return afterDe + others;
}

QString UI_Constructor::pickJttyCallsign(QString const &rowText) {
    bool obvious = false;
    QStringList const calls = jttyCallsOnLine(rowText, &obvious);
    if (calls.isEmpty()) return QString();
    // [operator 2026-10-13, "T46KCL TU" at 1033] A lone callsign-shaped
    // word is NOT definitive: by the WSJT-X convention the first word is
    // the addressee, and a garbled call looks the same. Only a FORM
    // sender (obvious) is assigned without the menu; a single bare
    // candidate is offered as a one-entry menu for the operator to
    // confirm.
    if (obvious) return calls.first();
    QMenu menu(this);
    for (auto const &c : calls) menu.addAction(c);
    QAction *const picked = menu.exec(QCursor::pos());
    return picked ? picked->text() : QString();
}

void UI_Constructor::applyJttyPick(int offset) {
    if (offset < 0) return;
    // [operator 2026-10-13, NP2GG/KZ9V] A station row in callsign mode:
    // the armed click recorded its call; select it and nothing else.
    QString const rowCall = m_jttyPickCall;
    m_jttyPickCall.clear();
    if (!rowCall.isEmpty()) {
        qWarning() << "[UI] JTTY station row selected:" << rowCall;
        selectCallsign(rowCall);
        return;
    }
    // Locate the row by its offset: the table may have been rebuilt
    // since the click that armed this pick (#298). In callsign mode
    // the row wanted is the UNKNOWN one at that offset (blank call),
    // never one of the station rows sharing the offset.
    QTableWidgetItem *mi = nullptr;
    for (int r = 0; r < ui->tableWidgetRXAll->rowCount(); ++r) {
        auto *oi = ui->tableWidgetRXAll->item(r, BAOffset);
        if (!oi || oi->data(Qt::UserRole).toInt() != offset) continue;
        if (bandListByCall()) {
            auto *ci = ui->tableWidgetRXAll->item(r, BACallsign);
            if (ci && !ci->data(Qt::UserRole).toString().isEmpty()) continue;
        } else {
            // [audit L11] offset mode emits a JS8 row and a JTTY row at
            // one key, JS8 first: the pick reads the JTTY row
            auto *si = ui->tableWidgetRXAll->item(r, BASpeed);
            if (!si || si->data(Qt::UserRole).toInt() != Varicode::JS8CallJTTY)
                continue;
        }
        mi = ui->tableWidgetRXAll->item(r, BAMessage);
        break;
    }
    if (!mi) return;
    QString const chosen = pickJttyCallsign(mi->text());
    if (chosen.isEmpty()) return;
    m_jttyRowCall[offset] = chosen;
    qWarning() << "[UI] JTTY row" << offset << "assigned to" << chosen;
    // [operator 2026-10-12] The pick is the operator's attribution: the
    // station goes on the map and the waterfall now, at the line's
    // newest SNR, not only on the next message it sends.
    {
        // [audit T5] the picked LINE's newest SNR -- the station the
        // operator just named sent it -- not the newest line anywhere
        // that mentions the call
        auto const &line = m_jttyActivity.value(offset);
        int const snr = line.isEmpty() ? -99 : line.last().snr;
        jttyNoteStation(chosen, QString(), offset, snr,
                        static_cast<std::int64_t>(operatingDial()),
                        /*addressedToMe=*/false, -99, /*label=*/false);
    }
    // Selects only; the double-click adopts the row's speed itself
    // (bandActivityDoubleClick), as for every other row.
    selectCallsign(chosen);
    displayBandActivity();
}

// A JTTY station we heard: the waterfall label at its offset (under the
// same "show calls on waterfall" setting as JS8) and the Spots Map's two
// on-air records, the same pair a JS8 decode makes (the station at its
// transmit frequency; me hearing it at our SNR), tagged JTTY so the JTTY
// context draws them. An empty grid falls back to the map's grid bank.
// ONE place: the parsed sender of a line, and the operator's pick.
void UI_Constructor::jttyNoteStation(QString const &call, QString const &grid,
                                     int offset, int snr, std::int64_t dial,
                                     bool addressedToMe, int theirSnrOfMe,
                                     bool label, bool js8Station) {
    if (call.isEmpty()) return;
    if (label) {
        m_wideGraph->setCallsignOverlayEnabled(m_config.show_calls_on_waterfall());
        m_wideGraph->annotateCall(call, offset, Varicode::JS8CallJTTY);
    }
    // [operator 2026-10-14, "in JS8 mode JTTY is only a speed"] A JS8
    // station heard at JTTY speed goes into the ordinary call list with
    // its speed, like any speed (not reported again: the caller already
    // did), and onto the Spots Map as JS8, so the JS8 map shows it.
    QString const mapMode = js8Station ? QStringLiteral("JS8")
                                       : QStringLiteral("JTTY");
    if (js8Station) {
        CallDetail cd = {};
        cd.call = call;
        cd.grid = grid;
        cd.dial = static_cast<int>(dial);
        cd.offset = offset;
        cd.utcTimestamp = DriftingDateTime::currentDateTimeUtc();
        cd.snr = snr;
        cd.bits = Varicode::JS8CallFirst | Varicode::JS8CallLast;
        cd.tdrift = 0.0f;
        cd.submode = Varicode::JS8CallJTTY;
        logCallActivity(cd, /*spot=*/false);
    }
    // [JTTY step 3, operator 2026-10-12] ... and the station enters the
    // JTTY callsign list at the same moment (its own list, see
    // m_jttyCallActivity). A known grid is never replaced by an empty one.
    else {
        CallDetail &cd = m_jttyCallActivity[call];
        cd.call = call;
        if (!grid.isEmpty()) cd.grid = grid;
        cd.dial = static_cast<int>(dial);
        cd.offset = offset;
        cd.utcTimestamp = DriftingDateTime::currentDateTimeUtc();
        cd.snr = snr;
        cd.bits = Varicode::JS8CallFirst | Varicode::JS8CallLast;
        cd.tdrift = 0.0f;
        cd.submode = Varicode::JS8CallJTTY;
        cd.absPos = 0;
        ++m_callActivityVersion; // the once-per-second tick rebuilds the pane
    }
    if (!m_spotMapWindow) return;
    QString const band = m_config.bands()->find(static_cast<Radio::Frequency>(dial));
    QString const myC = m_config.my_callsign().trimmed().toUpper();
    qint64 const txHz = dial + offset;
    m_spotMapWindow->addHearingReport(
        band, call, grid, {}, {}, /*reportedToMeSnr=*/-99,
        QDateTime{}, /*heardSnr=*/-99, /*source=*/QString{},
        /*hearerRfHz=*/txHz, /*edgeHz=*/0,
        /*edgeSource=*/QString{}, mapMode);
    m_spotMapWindow->addHearingReport(
        band, myC, m_config.my_grid(), {call}, {grid},
        /*reportedToMeSnr=*/-99, QDateTime{},
        /*heardSnr=*/snr, /*source=*/QString{},
        /*hearerRfHz=*/0, /*edgeHz=*/txHz,
        /*edgeSource=*/QString{}, mapMode);
    // [operator 2026-10-12, "N4NM not shown, we hear each other"] A line
    // addressed to me IS the observation "call heard WM8Q": the My view
    // draws only from that edge, and it colours the dot with their
    // report of my signal when the line carries one.
    if (addressedToMe) {
        qCWarning(mainwindow_js8) << "[JTTY] heard-me record:" << call
                                  << "snr of me" << theirSnrOfMe;
        m_spotMapWindow->addHearingReport(
            band, call, grid, {myC}, {m_config.my_grid()},
            /*reportedToMeSnr=*/theirSnrOfMe, QDateTime{},
            /*heardSnr=*/theirSnrOfMe, /*source=*/QString{},
            /*hearerRfHz=*/txHz, /*edgeHz=*/txHz,
            /*edgeSource=*/QString{}, mapMode);
    }
}

#endif // JS8_ENABLE_JTTY

bool UI_Constructor::onJttyFrequency() const {
    return isJttyFrequency(const_cast<UI_Constructor *>(this)->operatingDial());
}

// ONE authority for "this dial is a JTTY frequency": our own dial
// (onJttyFrequency) and an API client's target dial (RIG.SET_FREQ).
bool UI_Constructor::isJttyFrequency(Radio::Frequency dial) const {
#ifdef JS8_ENABLE_JTTY
    // [operator 2026-10-15, truth table row 4] A MAGNET station overrides
    // the frequency table's JTTY marking: every frequency is JS8 to it.
    if (m_superSpotterSeen) return false;
    for (auto const &it : m_config.frequencies()->frequency_list())
        if (it.frequency_ == dial && it.mode_ == Modes::JTTY)
            return true;
#else
    Q_UNUSED(dial);
#endif
    return false;
}

bool UI_Constructor::js8DecodesShown() const {
    // row 2: a JTTY-only frequency carries no JS8 speed (MAGNET excepted,
    // inside onJttyFrequency)
    // [operator 2026-10-25] "in jtty mode, we should not show decodes for
    // any legacy JS8 mode speeds, no waterfall labels, no band activity
    // lines (it's OK if the decoder(s) run)": JTTY MODE on a JS8+JTTY
    // frequency too, not only a JTTY-only frequency (jttyMode covers both).
    return !jttyMode();
}

#ifdef JS8_ENABLE_JTTY
bool UI_Constructor::jttyDecodesShown() const {
    if (m_superSpotterSeen) return false;                       // row 4
    // [operator 2026-10-15, amended] JTTY MODE always shows JTTY (a JTTY
    // frequency, or the Mode menu's JTTY on a JS8+JTTY one); in JS8 mode
    // -- a JS8-only, JS8+JTTY or unlisted frequency -- the switch decides
    if (jttyMode()) return true;
    return m_jttyDecodeShown;
}

// The switch: the Mode menu, and JTTY speed chosen for transmit (which
// turns it ON and leaves it on, as Subspace does its own). Persisted per
// configuration; the display is redrawn at once so rows already shown
// for JTTY appear or vanish with it.
void UI_Constructor::setJttyDecodeShown(bool on, QString const &reason) {
    if (m_jttyDecodeShown == on) return;
    m_jttyDecodeShown = on;
    m_settings->setValue("SsJttyDecodeShown", on);
    if (m_actionJttyDecode && m_actionJttyDecode->isChecked() != on) {
        m_actionJttyDecode->blockSignals(true);
        m_actionJttyDecode->setChecked(on);
        m_actionJttyDecode->blockSignals(false);
    }
    qWarning() << "[JTTY] decoding of JTTY speed" << (on ? "ON" : "OFF")
               << "--" << reason;
    ++m_callActivityVersion;
    displayActivity(true);
}

bool UI_Constructor::onSharedJttyFrequency() const {
    if (m_superSpotterSeen) return false; // row 4, as onJttyFrequency
    auto const dial = const_cast<UI_Constructor *>(this)->operatingDial();
    for (auto const &it : m_config.frequencies()->frequency_list())
        if (it.frequency_ == dial && it.mode_ == Modes::JS8_JTTY)
            return true;
    return false;
}

#endif

bool UI_Constructor::jttyMode() const {
#ifdef JS8_ENABLE_JTTY
    return onJttyFrequency() || ui->actionModeJTTY->isChecked();
#else
    return false;
#endif
}

QMap<QString, UI_Constructor::CallDetail> const &
UI_Constructor::shownCallActivity() const {
#ifdef JS8_ENABLE_JTTY
    if (jttyMode()) return m_jttyCallActivity;
#endif
    return m_callActivity;
}

void UI_Constructor::logTransmitEntry() {
#ifdef JS8_ENABLE_JTTY
    if (m_nSubMode == Varicode::JS8CallJTTY) {
        writeJttyTxt(QStringLiteral("%1  Transmitting %2  %3")
                         .arg(DriftingDateTime::currentDateTimeUtc().toString(
                             QStringLiteral("yyyy-MM-dd hh:mm:ss")))
                         // [#309] the on-air offset, not the split audio tone
                         .arg(static_cast<int>(freq()), 5)
                         .arg(m_currentMessage.trimmed()));
        return;
    }
#endif
    write_transmit_entry("ALL.TXT");
}

void UI_Constructor::writeAllTxt(QStringView message) {
    if (!m_config.write_logs())
        return;

    // Write decoded text to file "ALL.TXT".

    QFile f{m_config.writeable_data_dir().absoluteFilePath("ALL.TXT")};

    if (f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Append)) {
        QTextStream out(&f);

        // [alldate 2026-09-06] This routine now owns the date-rollover
        // check (one authority): a header is written at startup / after
        // erase (m_RxLog) AND whenever the UTC date changed since the
        // last header. Previously the rollover lived in the decode-pass
        // preparation, which noclassic idled for Subspace-only sessions.
        QDate const utcDate = DriftingDateTime::currentDateTimeUtc().date();
        if (m_RxLog == 1 || utcDate != m_lastAllTxtHeaderDate) {
            out << DriftingDateTime::currentDateTimeUtc().toString(
                       "yyyy-MM-dd hh:mm:ss")
                << "  " << qSetRealNumberPrecision(12) << (m_freqNominal / 1.e6)
                << " MHz  JS8" << Qt::endl;

            m_RxLog = 0;
            m_lastAllTxtHeaderDate = utcDate;
        }

        out << message << Qt::endl;

        f.close();
    } else {
        JS8MessageBox::warning_message(this, tr("File Open Error"),
                                       tr("Cannot open \"%1\" for append: %2")
                                           .arg(f.fileName())
                                           .arg(f.errorString()));
    }
}

void UI_Constructor::writeMsgTxt(QStringView message, int snr, int offset) {
    if (!m_config.write_logs())
        return;

    // Write decoded text to file "DIRECTED.TXT".

    QFile f{m_config.writeable_data_dir().absoluteFilePath("DIRECTED.TXT")};

    if (f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Append)) {
        QTextStream out(&f);
        QString output = DriftingDateTime::currentDateTimeUtc().toString(
                             "yyyy-MM-dd hh:mm:ss") %
                         "\t" % Radio::frequency_MHz_string(m_freqNominal) %
                         "\t" % QString::number(offset) % "\t" %
                         Varicode::formatSNR(snr) % "\t" % message;

        out << output << Qt::endl;

        f.close();
    } else {
        JS8MessageBox::warning_message(this, tr("File Open Error"),
                                       tr("Cannot open \"%1\" for append: %2")
                                           .arg(f.fileName())
                                           .arg(f.errorString()));
    }
}

QByteArray UI_Constructor::wisdomFileName() const {
    return QDir::toNativeSeparators(
               m_config.writeable_data_dir().absoluteFilePath(
                   "js8call_wisdom.dat"))
        .toLocal8Bit();
}


#ifdef JS8_ENABLE_FT2
void UI_Constructor::l2DecodeDone() {
    auto now = QDateTime::currentMSecsSinceEpoch();
    auto delay = m_l2DecodeFinishedMs > 0 ? now - m_l2DecodeFinishedMs : -1;
    if (delay > 500)
        qCDebug(mainwindow_js8) << "[FT2-L2] signal delivery delay:" << delay << "ms";
    m_l2Decoding = false;
    m_l2DecodeStartedMs = 0;   // [l2watch] latch released normally
    m_l2StuckWarned = false;
    // Immediately start next decode — no waiting for timer.
    l2TryDecode("chain");
}

// [ssdetect, operator ruling 2026-09-08] ONE authority for the
// Subspace-decode switch. The menu item that drives it exists only
// on stations where the SuperSpotter client signature has been seen
// (noteSuperSpotterSeen); the general public never sees any of
// this. Disable is REFUSED (forced back on) whenever Subspace
// decode is load-bearing: operator in Subspace mode, active ARQ
// either direction, auto-route run, or the sticky ARQ multi-mode
// override — mode discipline over convenience.
void UI_Constructor::setSubspaceDecodeEnabled(bool enabled,
                                              QString const &reason) {
    if (!enabled && m_nSubMode == Varicode::JS8CallFT2) {
        // [ssdetect ruling 2026-09-08] De-selecting Subspace decoding
        // while Subspace speed is the current mode auto-switches to
        // Normal first (a mode we can no longer hear is not a mode to
        // sit in). setSubmode refuses during an active TX; if it
        // could not switch, the disable is refused too.
        setSubmode(Varicode::JS8CallNormal);
        if (m_nSubMode == Varicode::JS8CallFT2) {
            qWarning() << "[SSDETECT] disable REFUSED (mode switch to"
                       << "Normal blocked, likely TX active) reason:"
                       << reason;
            enabled = true;
        }
    }

    if (!enabled) {
        bool const loadBearing =
            m_reach.active ||
            (m_chunkedArq && (m_chunkedArq->hasActiveChunkSends() ||
                              m_chunkedArq->hasActiveRxTransfer()));
        if (loadBearing) {
            qWarning() << "[SSDETECT] disable REFUSED (active ARQ or"
                       << "auto-route) reason:" << reason;
            enabled = true;
        }
    }

    // An explicit set (either direction) ends any borrow: the
    // operator's choice is now whatever this call says.
    m_ssDecodeBorrowed = false;

    if (m_l2Enabled != enabled) {
        m_l2Enabled = enabled;
        qWarning() << "[SSDETECT] Subspace decode"
                   << (enabled ? "ENABLED" : "DISABLED")
                   << "reason:" << reason;
        if (enabled)
            l2TryDecode("ssdetect-enable");
    }

    m_settings->setValue("SubspaceDecodeEnabled", enabled);

    if (ui->actionModeSubspaceDecode &&
        ui->actionModeSubspaceDecode->isChecked() != enabled) {
        ui->actionModeSubspaceDecode->blockSignals(true);
        ui->actionModeSubspaceDecode->setChecked(enabled);
        ui->actionModeSubspaceDecode->blockSignals(false);
    }

    updateModeStatusLabel();
}

// [ssdetect] Detector latch: the SuperSpotter client is identified
// by its probe burst of API types that DO NOT EXIST
// (RX.GET_SELECTED_CALL / RX.GET_SELECTED / TX.GET_SELECTED_CALL /
// STATION.GET_SELECTED_CALL — js8spotter.py 9557-9561 in 2.9; no
// other client sends nonexistent types). Once seen, the Mode-menu
// switch is unlocked PERMANENTLY (persisted). Disclosed to Magnet
// management so a future SuperSpotter doesn't change the burst
// without warning us.
// [borrow] Unsolicited inbound ARQ while the operator's choice is
// OFF: run the scanner for the session WITHOUT touching the
// persisted choice or the menu checkmark. The 1 Hz service below
// returns to OFF when the session predicate goes false -- keyed on
// the predicate itself, not on end events, so completion, cancel,
// halt, and TIMEOUT all restore identically.
void UI_Constructor::borrowSubspaceDecodeForArq() {
    if (m_l2Enabled)
        return; // already hearing -- nothing to borrow
    m_ssDecodeBorrowed = true;
    m_l2Enabled = true;
    qWarning() << "[SSDETECT] Subspace decode BORROWED for inbound"
               << "ARQ session (operator choice stays OFF)";
    l2TryDecode("ssdetect-borrow");
    updateModeStatusLabel();
}

void UI_Constructor::serviceSubspaceDecodeBorrow() {
    if (!m_ssDecodeBorrowed)
        return;
    bool const active =
        m_chunkedArq && (m_chunkedArq->hasActiveChunkSends() ||
                         m_chunkedArq->hasActiveRxTransfer());
    if (active)
        return;
    m_ssDecodeBorrowed = false;
    m_l2Enabled = false;
    qWarning() << "[SSDETECT] Subspace decode borrow RETURNED"
               << "(ARQ session over) -- operator OFF restored";
    updateModeStatusLabel();
}

// [operator 2026-10-14] JTTY SPEED is hidden from MAGNET stations -- the
// same condition that SHOWS "Enable decoding of Subspace" (the persisted
// SuperSpotter latch): the Mode-menu "JS8 (JTTY ...)" item and the "J"
// speed button are invisible. JTTY MODE (its own menu item, and the
// JTTY frequencies) is untouched. Called at start-up and the moment the
// latch is set; nothing else makes these two visible again.
void UI_Constructor::applyMagnetJttyVisibility() {
    // [operator 2026-10-25] "don't show if Magnet identity: ... 'import
    // radio setup...' menu items" (and the JTTY Help > Subspace Edition
    // Guide entry, in on_actionSubspace_Guide_triggered). [operator
    // 2026-11-09] NOT the phone remote any more: MAGNET asked for it
    // (W5TTA, approved by K7RIE), so File > Phone remote... and its server
    // are the same on a MAGNET station as on any other.
    if (m_actionWsjtxImport) m_actionWsjtxImport->setVisible(!m_superSpotterSeen);
    // [operator 2026-10-25] and no JTTY entries in its frequency list
    if (m_superSpotterSeen) {
        if (int const n = m_config.dropJttyFrequencies())
            qWarning() << "[JTTY] MAGNET station:" << n
                       << "JTTY / JS8+JTTY frequency entries removed or made JS8";
    }
#ifdef JS8_ENABLE_JTTY
    bool const hide = m_superSpotterSeen;
    if (ui->actionModeJS8JTTY) ui->actionModeJS8JTTY->setVisible(!hide);
    if (ui->modeBtnJTTY) ui->modeBtnJTTY->setVisible(!hide);
    // [operator 2026-10-15] ...and the JTTY MODE item with the separator
    // above it (the menu's entry right before the item; the .ui gives
    // separators no name)
    if (ui->actionModeJTTY) {
        ui->actionModeJTTY->setVisible(!hide);
        auto const acts = ui->menuModeJS8->actions();
        int const at = acts.indexOf(ui->actionModeJTTY);
        if (at > 0 && acts.at(at - 1)->isSeparator())
            acts.at(at - 1)->setVisible(!hide);
    }
    if (hide)
        qWarning() << "[JTTY] MAGNET station: JTTY speed item and J button hidden";
    // [operator 2026-10-15, truth table row 4] A MAGNET station is never
    // in JTTY MODE: onJttyFrequency()/onSharedJttyFrequency() now answer
    // false for it, so the transition drops JTTY mode (restoring a speed
    // a JTTY frequency had stashed) and the rule below leaves JTTY speed.
    if (hide && ui->actionModeJTTY && ui->actionModeJTTY->isChecked())
        applyJttyModeTransition();
    // [operator 2026-10-14, "switch to Normal at that moment"] A MAGNET
    // station that is AT JTTY speed in JS8 mode when this applies (the
    // saved speed restored at start-up, or the latch set mid-session)
    // goes to Normal: the speed it can no longer see is not left in use.
    // JTTY MODE keeps its speed.
    if (hide && m_nSubMode == Varicode::JS8CallJTTY && !jttyMode()) {
        setSubmode(Varicode::JS8CallNormal);
        qWarning() << "[JTTY] MAGNET station at JTTY speed -> Normal"
                   << (m_nSubMode == Varicode::JS8CallNormal ? "" : "(refused: TX busy)");
    }
#endif
}

void UI_Constructor::noteSuperSpotterSeen() {
    if (m_superSpotterSeen)
        return;
    m_superSpotterSeen = true;
    m_settings->setValue("SuperSpotterSeen", true);
    if (ui->actionModeSubspaceDecode)
        ui->actionModeSubspaceDecode->setVisible(true);
    applyMagnetJttyVisibility(); // [operator 2026-10-14] same condition
    updateWindowTitle();
    qWarning() << "[SSDETECT] SuperSpotter client signature seen --"
               << "Subspace-decode menu switch unlocked permanently";
}

// [magtitle, operator 2026-09-08] The ONE window-title writer. On a
// Magnet-detected station the version segment reads
// "(v4.x.y.z - MAGNET)" -- parenthesized exactly so -- both at
// startup (persisted latch) and live at first detection.
void UI_Constructor::updateWindowTitle() {
    QString title = program_title();
#ifdef JS8_ENABLE_FT2
    if (m_superSpotterSeen) {
        static QRegularExpression const verRe(
            QStringLiteral(R"(\((v[0-9][0-9.]*)\))"));
        title.replace(verRe, QStringLiteral("(\\1 - MAGNET)"));
    }
#endif
    setWindowTitle(title);
}

// [TODO #113/#120 2026-07-24 l2watch] Real watchdog for the two decode
// latches. See the members in mainwindow.h for why this is needed.
//
// RECOVERY IS DELIBERATELY CONSERVATIVE. Two distinct failures hide
// behind "m_l2Decoding is still true":
//   (a) the task FINISHED but its finished() signal never reached us —
//       nothing is running, so clearing both latches is safe, and we
//       do it automatically and log it;
//   (b) the task is genuinely still running/wedged — clearing the
//       latches would let a second decode into the Fortran layer
//       concurrently, which is exactly what fortranLock exists to
//       prevent. So we do NOT clear; we warn loudly and visibly and
//       let the operator act.
// Guessing between the two is what a naive "just reset it" fix would
// do; isFinished() tells us which it is.
void UI_Constructor::l2DecodeWatchdogCheck() {
    if (!m_l2Enabled || !m_l2Decoding) {
        m_l2StuckWarned = false;
        return;
    }
    qint64 const now = QDateTime::currentMSecsSinceEpoch();
    if (m_l2DecodeStartedMs <= 0) return;
    qint64 const stuckMs = now - m_l2DecodeStartedMs;
    if (stuckMs < L2_DECODE_STUCK_MS) return;

    if (m_l2DecodeWatcher.isFinished()) {
        // (a) Lost completion — safe to recover, and self-healing.
        qWarning() << "[FT2-L2] WATCHDOG: decode latch stuck for"
                   << stuckMs << "ms but the task IS finished — the "
                      "finished() signal was lost. Clearing "
                      "m_l2Decoding + fortranLock and resuming decode.";
        m_l2Decoding = false;
        m_l2DecodeStartedMs = 0;
        JS8::DecodeFT2::fortranLock.store(false);
        m_l2StuckWarned = false;
        return;
    }
    // (b) Still running after the stuck threshold. Do NOT force-clear.
    if (!m_l2StuckWarned) {
        m_l2StuckWarned = true;
        qWarning() << "[FT2-L2] WATCHDOG: decode task STILL RUNNING"
                   << stuckMs << "ms after start (normal is ~1-2 s). "
                      "The receiver is deaf while this persists — "
                      "audio keeps flowing and the waterfall keeps "
                      "painting, but nothing will decode. NOT "
                      "force-clearing: a second decode would enter the "
                      "Fortran layer concurrently. Restart audio "
                      "devices or the application to recover.";
        showStatusMessage(
            tr("Decoder stalled — no decodes until audio is restarted"));
    }
}

void UI_Constructor::l2TryDecode(char const *source) {
    // [TODO #113/#120 l2watch] Log ONLY the abnormal gate state: a
    // decode task wedged >5 s (normal tasks finish in ~250 ms). The
    // routine closures (task in flight, transmitting, L2 disabled)
    // are normal operation and logged nothing tells us — Build 360
    // quieted them (166 lines/session of chatter). The wedge
    // detector this line exists for is preserved unchanged.
    // [TODO #311, operator 2026-10-20] No Subspace decode on a frequency
    // marked "JTTY" (JTTY-only; a MAGNET station has none). A "JS8+JTTY"
    // frequency keeps decoding, even in JTTY mode -- a Subspace decode
    // there hints the operator toward JS8 mode. The switch, its saved
    // value and checkmark are untouched: leaving the frequency resumes
    // decoding at the next tick. ARQ and routing are off there already.
    // [operator 2026-10-25, REPLACES the "keeps decoding, even in JTTY
    // mode" ruling above] "the subspace decoder is running when in jtty
    // mode on a shared JS8+JTTY freq, it should not be running": no
    // Subspace decode in JTTY MODE (jttyMode: a JTTY-only frequency, or
    // JTTY mode chosen on a JS8+JTTY one). Leaving JTTY mode resumes it
    // at the next tick.
    if (!m_l2Enabled || m_l2Decoding || m_transmitting || jttyMode()) {
        qint64 const now = QDateTime::currentMSecsSinceEpoch();
        if (m_l2Decoding && m_l2DecodeStartedMs > 0 &&
            now - m_l2DecodeStartedMs > 5000 &&
            now - m_l2LastGateLogMs > 10000) {
            m_l2LastGateLogMs = now;
            qCWarning(mainwindow_js8)
                << "[FT2-L2] decode gate closed: source=" << source
                << "decode task WEDGED for"
                << (now - m_l2DecodeStartedMs) << "ms";
        }
        return;
    }

    std::int64_t pos = m_l2RingPos.load(std::memory_order_acquire);
    if (pos < FT2_NMAX)
        return;  // ring buffer not yet full

    // Acquire Fortran lock via CAS
    bool expected = false;
    if (!JS8::DecodeFT2::fortranLock.compare_exchange_strong(expected, true)) {
        // [TODO #113/#120 l2watch] The other latch. Same rate limit —
        // a permanently-held fortranLock is the second way the decoder
        // dies silently, and it used to leave no trace at all.
        qint64 const nowLk = QDateTime::currentMSecsSinceEpoch();
        if (nowLk - m_l2LastGateLogMs > 10000) {
            m_l2LastGateLogMs = nowLk;
            qCWarning(mainwindow_js8)
                << "[FT2-L2] decode gate closed: fortranLock held; "
                   "source=" << source;
        }
        return;  // standard FT2 has the lock — will retry on next trigger
    }

    // Linearize the ring buffer into a contiguous array. pos is a
    // monotonic 64-bit sample counter, so (pos - validSamples) is the
    // write index of the oldest sample still in the buffer; modulo the
    // ring size gives its physical offset.
    int validSamples =
        (pos < FT2_L2_RINGSIZE) ? static_cast<int>(pos) : FT2_L2_RINGSIZE;
    auto linear = std::make_shared<std::array<std::int16_t, FT2_L2_RINGSIZE>>();
    std::int64_t ringStart = (pos - validSamples) % FT2_L2_RINGSIZE;
    for (int i = 0; i < validSamples; ++i)
        (*linear)[i] = m_l2RingBuf[(ringStart + i) % FT2_L2_RINGSIZE];
    // [BUILD 356 ringpurge/noisefill] Own-TX-era samples (older than
    // the TX-end watermark) are half-duplex garbage whose residual
    // energy at our own offset poisons the baseline/whitening
    // estimate — the root cause of "sync locked but 0 frames" on
    // every auto-ACK arriving within 7.5 s of our own unkey. They
    // must not reach the decoder — but neither may SILENCE (operator
    // catch 2026-08-03: an all-zeros half-window biases the noise
    // floor low, a mistake tried before). Fill instead with white
    // Gaussian noise MATCHED to the clean region's measured level:
    // statistically ordinary window, no residual, no floor skew.
    // White noise cannot false-sync (2.6 noise ceiling vs 3.0 gate,
    // 0/676 noise-only cycles) and the watermark-seeded RNG makes
    // the fill identical across passes (no phantom flicker). Decode-
    // thread only; audio callback and monotonic positions untouched.
    // [BUILD 356 nofill-switch] Compile-time kill switch for the
    // whole fill mechanism — 0 restores PRE-ringpurge behavior (raw
    // ring incl. own-TX residual) for A/B isolation against the
    // Mac-Mini resume-cycle audio oscillation finding. Flip to 1 and
    // recompile to restore the fill.
    // [BUILD 361.1 ringfill — RE-ENABLED 2026-08-07, Andy's call]
    // The "until we find that we need it" condition was met: at
    // Subspace cadence a peer's reply starts AT our unkey, so every
    // 7.5 s window fully containing the reply also contains our own
    // TX — first replies were structurally undecodable (field
    // 03:19-03:25Z: misses resolve at exactly TX-end + 7.5 s, the
    // ring horizon; offline, 3 s of own-TX overlap kills the window
    // while 0.2 s decodes 5/5). The new non-QDX audio path also
    // shows REAL TX ingress (own TX at sync 3+ in capture), making
    // the polluted window worse than the old chain.
#define L2_RING_FILL_ENABLED 1
    if (std::int64_t const basePos = pos - validSamples;
        L2_RING_FILL_ENABLED && m_l2ZeroBeforePos > basePos) {
        int const fillN = static_cast<int>(std::min<std::int64_t>(
            m_l2ZeroBeforePos - basePos, validSamples));
        int const cleanN = validSamples - fillN;
        // Need a usable level estimate; below ~0.1 s of clean audio
        // nothing is decodable yet anyway — zeros are fine that early.
        if (cleanN >= 1200) {
            double acc = 0.0;
            for (int i = fillN; i < validSamples; ++i)
                acc += std::abs(static_cast<double>((*linear)[i]));
            double const meanAbs = acc / cleanN;
            // Gaussian: E|x| = sigma*sqrt(2/pi) -> sigma = 1.2533*E|x|
            float const sigma = static_cast<float>(1.2533 * meanAbs);
            std::minstd_rand rng(
                static_cast<std::uint32_t>(m_l2ZeroBeforePos & 0x7fffffff));
            std::normal_distribution<float> gauss(0.0f, sigma);
            for (int i = 0; i < fillN; ++i)
                (*linear)[i] = static_cast<std::int16_t>(std::clamp(
                    gauss(rng), -32000.0f, 32000.0f));
        } else {
            std::fill_n(linear->begin(), fillN, std::int16_t{0});
        }
    }

    auto buf = linear;

    // DIAG BUILD 51: suppressed — fires every few seconds (revert in Build 52)
    // qWarning() << "[FT2-L2]" << source << ": validSamples=" << validSamples
    //            << "ringPos=" << pos << "nknown=" << m_l2NKnown;

    // Use last decoded frequency for candidate prioritization (not UI cursor)
    int nfqso = m_l2SignalFreq > 0 ? m_l2SignalFreq : dec_data.params.nfqso;
    int nfa = dec_data.params.nfa;
    int nfb = dec_data.params.nfb;
    int utc = dec_data.params.nutc;

    // Snapshot known bits for the async thread
    std::int8_t knownSnap[77 * 20];
    std::memcpy(knownSnap, m_l2KnownBits, sizeof(knownSnap));
    int nknownSnap = m_l2NKnown;

    // [BUILD 294] Capture the snapshot's global base position so the
    // L2 callback can compute the absolute global sample-position for
    // each decoded frame. (pos - validSamples) is the global sample
    // position of buf[0]; adding the per-frame ibest (recovered from
    // the decoded event's xdt) yields an absPos that's identical
    // across decode passes for the same physical frame.
    std::int64_t const snapBasePos = pos - validSamples;
    // [dialstamp 2026-09-11] The dial this snapshot's audio was received
    // on. Captured HERE, on the GUI thread, at snapshot time -- the
    // Subspace counterpart of m_decoderBusyFreq, which the normal decoder
    // captures at its cycle start. Rides into the pass with snapBasePos
    // and is stamped on every decode in the emitter below. Residual
    // imprecision is the ring depth (7.5 s), the same one-capture-per-
    // window granularity the normal decoder already accepts.
    std::int64_t const snapDial =
        static_cast<std::int64_t>(operatingDial()); // [#256]
    m_l2Decoding = true;
    m_l2DecodeStartedMs = QDateTime::currentMSecsSinceEpoch();  // [l2watch]
    m_l2DecodeWatcher.setFuture(QtConcurrent::run(
        [buf, nfqso, nfa, nfb, utc, knownSnap, nknownSnap, snapBasePos,
         snapDial, this]() {
        auto t0 = QDateTime::currentMSecsSinceEpoch();

        // --- Sync monitor: scan for Costas tones before full decode ---
        // Build frequency grid: if we have a known signal freq, scan tight
        // around it; otherwise scan the full passband in 50 Hz steps.
        int useNfqsoOnly = 0;
        int scanNfqso = nfqso;
        float syncBest = -99.0f;
        float syncFreq = 0.0f;
        int syncIbest = -1, syncIdf = 0;

        // [BUILD 359 fullscan, field 2026-08-06] The sync scan sweeps
        // the FULL passband on EVERY pass. The old ±100 Hz tunnel
        // around the last-decoded frequency made the receiver a
        // one-station radio: WM8Q decoding at 1513 every 15 s kept
        // the tunnel at 1413-1613 permanently, and WM8Q/P at 1971 —
        // sync 3.4-4.5, cleanly decodable when pinned — was never
        // scanned again after the session's first decode set the
        // tunnel. The internal full-band fallback (getcandidates2)
        // demonstrably fails to surface such signals (0 decodes
        // across a whole capture that the grid scan + pinned deep
        // decode gets 20/20 on — autopsy = TODO #138), so the grid
        // scan is the load-bearing finder and must see everything.
        // ft2_sync_scan_c's per-point idf refinement is ±12 Hz
        // (idf loop in ft2_modem.cpp), so the grid step must be
        // <= 25 Hz or the band has dead zones the scan cannot see:
        // a 50 Hz step left 26 Hz-wide blind stripes at grid+13..37,
        // and a live signal at 1971 (+21/-29 from its neighbors) sat
        // in one — the .359.1 live-test failure. 25 Hz puts every
        // frequency within 12.5 Hz of a grid point, inside idf
        // reach. Known limitation: the scan returns ONE best peak,
        // so two stations keying SIMULTANEOUSLY still resolve
        // strongest-first (multi-peak scan = TODO #139).
        constexpr int MAX_SCAN_FREQS = 84;
        float scanFreqs[MAX_SCAN_FREQS];
        int nScanFreqs = 0;
        for (int f = nfa; f <= nfb && nScanFreqs < MAX_SCAN_FREQS; f += 25)
            scanFreqs[nScanFreqs++] = static_cast<float>(f);

        if (nScanFreqs > 0) {
            auto tSync = QDateTime::currentMSecsSinceEpoch();
            ft2_sync_scan_c(buf->data(), nScanFreqs, scanFreqs,
                            &syncBest, &syncFreq, &syncIbest, &syncIdf);
            auto syncMs = QDateTime::currentMSecsSinceEpoch() - tSync;

            // [RX-PROBE 2026-06-09 / #120pt2 2026-07-24] Actually
            // visible now (was qCDebug, suppressed at the default
            // Warning level despite the "bumped to qWarning" comment —
            // that reversion is why every missed-ACK hunt was blind).
            // Gated on syncBest >= SYNC_NOISE_FLOOR so dead air stays
            // silent: a line appears only when the scan saw
            // above-noise Costas structure. In a listen window this
            // tells us directly whether the incoming ACK's Costas was
            // (a) not present (<floor, no line), (b) marginal
            // (floor..3.0, seen-but-rejected), or (c) strong (>=3.0,
            // full decode attempted — see the decode-result line for
            // whether it actually yielded the ACK or locked own-TX
            // residual at the same offset). ~1-2 s cadence, not the
            // per-sample readData path.
            constexpr float SYNC_NOISE_FLOOR = 2.60f;
            // [BUILD 356 quietlog] Per-pass probe line DISABLED
            // (operator, 2026-08-03: forensic detail was filling the
            // diag log). Flip to 1 + recompile for the next decode
            // hunt — this line was the key instrument of the
            // ringpurge forensics.
#define JS8_VERBOSE_RX_PROBE 0
#if JS8_VERBOSE_RX_PROBE
            if (syncBest >= SYNC_NOISE_FLOOR) {
                qCWarning(mainwindow_js8)
                    << "[RX-PROBE] L2 sync scan:" << syncMs << "ms"
                    << "nfreqs=" << nScanFreqs
                    << "sync=" << syncBest << "freq=" << syncFreq
                    << "ibest=" << syncIbest << "idf=" << syncIdf
                    << (syncBest >= 3.00f ? "[>=3.0 will decode]"
                                          : "[<3.0 REJECTED]");
            }
#else
            (void)syncMs;
#endif

            if (syncBest >= 3.00f) {
                // Strong sync well above noise floor (~2.6) — skip getcandidates2
                useNfqsoOnly = 1;
                // [BUILD 361.4 pinfix] Pin at the REFINED frequency
                // (grid + idf), not the bare grid point. nfqso_only=1
                // uses the pin EXACTLY (ft2_modem.cpp ~1092), and the
                // grid is 25 Hz — a true peak up to 13 Hz off the
                // grid point could fail its own pinned decode.
                scanNfqso = static_cast<int>(syncFreq + 0.5f) + syncIdf;
            }
        }

        // [2026-07-22] REMOVED: this set showRejected from a callsign test
        // (startsWith("WM8Q")), which made rejected frames enter the decode
        // pipeline as "<REJECTED> ..." text and corrupt multi-frame
        // messages — on the developer's own stations only. A debug hook
        // must never be keyed on callsign, and must never alter data
        // handling. Rejected frames are still fully logged by the decoder.

        std::int8_t newBits[77 * 20] = {};
        int nNewDecoded = 0;
        float decodedFreq = 0.0f;
        auto const l2Emitter =
            [this, snapBasePos, snapDial](JS8::Event::Variant const &ev) {
                // [BUILD 295] Compute absolute global sample position
                // for Decoded events so processBufferedActivity can
                // sort frames by TX order across multiple sliding-
                // window decode passes.
                //
                // Build 294 had a unit-mismatch bug: snapBasePos is
                // in 12 kHz sample units (matches m_l2RingPos), but
                // ibest computed as (xdt+0.5)*1333.33 is in DECIMATED
                // sample units (1333.33 ≈ 12000/9 = 9-sample bins).
                // Adding mismatched units produced absPos values that
                // varied across decode passes for the same physical
                // frame: pass 1 vs pass 2 differed by ~747 absPos for
                // a 70 ms inter-pass interval (snapBasePos delta of
                // 840 vs ibest delta of only 93). Sort+dedup both
                // failed silently — same frame wasn't recognized as
                // a duplicate, and ordering across passes was wrong.
                //
                // Fix: compute the frame's sample position WITHIN the
                // snapshot in 12 kHz units directly: (xdt + 0.5) *
                // 12000. Then absPos = snapBasePos + that, in
                // consistent 12 kHz sample units. Invariant across
                // passes: snapBasePos increases by the same amount
                // the in-snapshot position decreases.
                JS8::Event::Variant ev2 = ev;
                if (auto *d = std::get_if<JS8::Event::Decoded>(&ev2)) {
                    std::int64_t const samplePosInSnap =
                        static_cast<std::int64_t>((d->xdt + 0.5f) * 12000.0f);
                    d->absPos = snapBasePos + samplePosInSnap;
                    d->dial = snapDial;   // [dialstamp] see JS8.h
                }
                QMetaObject::invokeMethod(this, [this, ev2]() {
                    processDecodeEvent(ev2);
                }, Qt::QueuedConnection);
            };
        JS8::DecodeFT2::decodeL2(buf->data(), scanNfqso, nfa, nfb, utc,
            l2Emitter,
            knownSnap, nknownSnap,
            newBits, &nNewDecoded,
            useNfqsoOnly, &decodedFreq,
            syncBest);
        // [BUILD 361.4 fbretry] A pinned pass that yields nothing must
        // not discard the pass. The scan's single best peak is often a
        // SIDELOBE of a strong signal (probe 2026-08-07 04:10Z: best
        // sync 3.0-4.5 at 2100-2175 while the true signal at 2207 sat
        // decodable — live 3/11 vs offline 11/11 on identical audio;
        // the one live decode came via FULL-SCAN the moment the
        // sidelobe dipped below the 3.0 gate). Retry the same window
        // with the full-band candidate search instead of wasting it.
        if (useNfqsoOnly && nNewDecoded == 0) {
            JS8::DecodeFT2::decodeL2(buf->data(), 0, nfa, nfb, utc,
                l2Emitter,
                knownSnap, nknownSnap,
                newBits, &nNewDecoded,
                0, &decodedFreq);
#if JS8_VERBOSE_RX_PROBE
            if (nNewDecoded > 0)
                qCWarning(mainwindow_js8)
                    << "[RX-PROBE] pinned pass empty -> full-band retry"
                    << "decoded" << nNewDecoded;
#endif
        }
        auto elapsed = QDateTime::currentMSecsSinceEpoch() - t0;
        // [RX-PROBE 2026-06-09 / #120pt2 2026-07-24] Visible now, and
        // this is the decisive line for the missed-ACK question. It
        // fires whenever a full decode was ATTEMPTED (useNfqsoOnly:
        // sync crossed 3.0) or anything decoded. The pattern that
        // proves own-TX pollution: SYNC-HIT with ndecoded=0 (or a
        // decode of a frame that is NOT the ACK) during a listen
        // window — sync locked a strong candidate but it was not the
        // ACK. The pattern that proves marginal-signal: no SYNC-HIT at
        // all in the window (sync never reached 3.0). Silent when
        // nothing was attempted, so no flood.
        // [BUILD 356 quietlog] Per-pass decode-result line DISABLED
        // (same flag as the sync-scan line above).
#if JS8_VERBOSE_RX_PROBE
        if (useNfqsoOnly || nNewDecoded > 0) {
            qCWarning(mainwindow_js8)
                << "[RX-PROBE] L2 decode took" << elapsed << "ms"
                << "ndecoded=" << nNewDecoded << "nknown=" << nknownSnap
                << (useNfqsoOnly ? "SYNC-HIT" : "FULL-SCAN")
                << "sync=" << syncBest
                << (useNfqsoOnly && nNewDecoded == 0
                        ? "[locked sync but 0 frames — own-TX residual "
                          "or LDPC fail]"
                        : "");
        }
#endif
        m_l2DecodeFinishedMs = QDateTime::currentMSecsSinceEpoch();
        if (elapsed > 3000) {
            qWarning() << "[FT2-L2] WARNING: decode cycle approaching buffer limit (7500ms)";
        }

        // Expire known frames older than one full buffer (90K samples).
        // m_l2RingPos is now a monotonic 64-bit counter, so the age is
        // just (curPos - knownPos), no wrap adjustments. Prior impl
        // wrapped ringPos at 180000 back to 90000 and the expiration
        // logic only caught half-cycle wraps; entries whose knownPos
        // landed near a wrap boundary could persist indefinitely, which
        // is why WM8Q/P's repeating beacon would go undecodable for
        // minutes at a time under the old code.
        std::int64_t curPos = m_l2RingPos.load(std::memory_order_relaxed);
        int i = 0;
        while (i < m_l2NKnown) {
            std::int64_t age = curPos - m_l2KnownPos[i];
            if (age > FT2_L2_RINGSIZE) {
                // This known frame is old enough to have left the buffer
                qCDebug(mainwindow_js8) << "[FT2-L2] expiring known frame" << i
                            << "age=" << age;
                int remaining = m_l2NKnown - i - 1;
                if (remaining > 0) {
                    std::memmove(m_l2KnownBits + i * 77,
                                 m_l2KnownBits + (i + 1) * 77,
                                 remaining * 77);
                    // [BUILD 361.2 knownfix] sizeof(int) here since
                    // Build 45 — but the array became std::int64_t
                    // when positions went monotonic, so compaction
                    // moved HALF of each entry, splicing neighboring
                    // positions into garbage. Corrupted entries with
                    // pos > curPos get negative age and NEVER expire:
                    // the list accumulates immortal suppressors of
                    // real frame bits, and any repeating message
                    // matching one is threshold-suppressed for
                    // minutes (field: 3 of 11 identical beacons
                    // decoded, 2026-08-07 03:44Z).
                    std::memmove(m_l2KnownPos + i,
                                 m_l2KnownPos + i + 1,
                                 remaining * sizeof(*m_l2KnownPos));
                }
                m_l2NKnown--;
            } else {
                i++;
            }
        }

        // Add newly decoded frames to known list
        if (nNewDecoded > 0) {
            for (int d = 0; d < nNewDecoded && m_l2NKnown < 20; d++) {
                std::memcpy(m_l2KnownBits + m_l2NKnown * 77,
                            newBits + d * 77, 77);
                m_l2KnownPos[m_l2NKnown] = curPos;
                m_l2NKnown++;
            }
            // Track signal frequency for candidate prioritization
            if (decodedFreq > 0.0f)
                m_l2SignalFreq = static_cast<int>(decodedFreq + 0.5f);
        }

        JS8::DecodeFT2::fortranLock.store(false);
    }));
}
#endif

Q_LOGGING_CATEGORY(decoder_js8, "decoder.js8", QtWarningMsg)
Q_LOGGING_CATEGORY(mainwindow_js8, "mainwindow.js8", QtWarningMsg)
