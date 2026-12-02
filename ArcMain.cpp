#include <QCoreApplication>
#include <QSocketNotifier>
#include <QTimer>
#include <QDebug>
#include <QQueue>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHash>
#include <functional>
#include <cmath>
#include <alsa/asoundlib.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <memory>
#include <vector>
#include "ControlInterface.hpp"

class ArcMidi : public QObject {
    snd_seq_t *seq = nullptr;
    int port = -1, sourceClient = -1, sourcePort = -1;
    std::unique_ptr<clControlInterface> ci;
    QTimer retry, timeout;
    QQueue<int> pending;
    QString host;
    QJsonObject config, macro;
    QQueue<std::function<void()>> steps;
    bool macroActive=false, abortRequested=false, seen=false, stopIssued=false, modeChange=false;
    int playback=-1, mode=-1, f1=-1, fn=-1, shaping=-1, rate=-1, transport=-1;
    double volume=0, savedVolume=0;
    QString matrix, input;
    int originalPlayback=0, targetMode=-1, targetRate=-1, targetF1=-1, targetFn=-1, targetShaper=-1;
    QHash<QString,int> modes, filters, shapers;
    QHash<unsigned,int> rates;
    QStringList inputs;
    std::function<bool()> validate;
    static constexpr int CONNECTION_LED_NOTE = 68;
    bool ledConnected = false;
    static constexpr int VOLUME_LED_FIRST = 58, VOLUME_LED_COUNT = 4;
    double volumePresets[VOLUME_LED_COUNT] = {-45.0, -30.0, -15.0, -6.0};
    bool volumeKnown = false;
    int volumeLEDCache[VOLUME_LED_COUNT] = {-1, -1, -1, -1};
    void resetVolumeLEDCache() {
        for (auto &cached : volumeLEDCache) cached = -1;
    }
    void clearVolumeLEDs() {
        for (int i=0; i<VOLUME_LED_COUNT; ++i) setButtonLED(VOLUME_LED_FIRST+i, false);
        resetVolumeLEDCache();
    }
    void refreshVolumeLEDs() {
        int active = -1;
        if (volumeKnown) {
            for (int i=0; i<VOLUME_LED_COUNT; ++i)
                if (volume >= volumePresets[i]) active = i;
        }
        for (int i=0; i<VOLUME_LED_COUNT; ++i) {
            if (i != active && volumeLEDCache[i] != 0 && setButtonLED(VOLUME_LED_FIRST+i, false))
                volumeLEDCache[i] = 0;
        }
        if (active >= 0 && volumeLEDCache[active] != 1 && setButtonLED(VOLUME_LED_FIRST+active, true))
            volumeLEDCache[active] = 1;
    }
    int activeMacroNote = -1, completedMacroNote = -1;
    bool setButtonLED(int note, bool enabled) {
        if (!seq || !ledConnected || port < 0 || sourceClient < 0 || sourcePort < 0) return false;
        snd_seq_event_t ev;
        snd_seq_ev_clear(&ev);
        snd_seq_ev_set_source(&ev, port);
        snd_seq_ev_set_dest(&ev, sourceClient, sourcePort);
        snd_seq_ev_set_direct(&ev);
        snd_seq_ev_set_noteon(&ev, 0, note, enabled ? 127 : 0);
        int rc = snd_seq_event_output_direct(seq, &ev);
        if (rc < 0) qWarning("ARC LED: %s", snd_strerror(rc));
        return rc >= 0;
    }
    void clearMacroLEDs() {
        activeMacroNote = completedMacroNote = -1;
        for (int n=54; n<=57; ++n) setButtonLED(n, false);
    }
    void refreshPlaybackLEDs() {
        setButtonLED(62, playback == 2);
        setButtonLED(63, playback == 0);
    }
    void pulseLED(int note) {
        setButtonLED(note, true);
        QTimer::singleShot(150, this, [this,note]{setButtonLED(note,false);});
    }
    void fail(const QString &why) {
        clearMacroLEDs();
        qWarning() << "Macro/command failed:" << why;
        steps.clear(); pending.clear(); macroActive=false; abortRequested=false;
        if (ready && ci && ci->isConnected() && stopIssued) pending.enqueue(63);
    }
    void step(std::function<void()> send, std::function<bool()> check = {}) {
        steps.enqueue([this,send,check] { seen=false; validate=check; busy=true; timeout.start(10000); send(); });
    }
    void queryState(std::function<bool()> check) { step([this]{ci->state();},[this,check]{return seen && check();}); }
    void startMacro(int n) {
        macro=config.value("macros").toObject().value(QString::number(n)).toObject();
        if(macro.isEmpty()) return;
        clearMacroLEDs(); activeMacroNote=n+53;
        macroActive=true; stopIssued=false; modeChange=false;
        queryState([this]{originalPlayback=playback; savedVolume=volume; return playback>=0 && playback<=2;});
        step([this]{modes.clear();ci->getModes();},[this]{
            const QString requested=macro.value("mode").toString();
            if(requested!="PCM" && requested!="SDM") return false;
            targetMode=modes.value(requested=="SDM"?"SDM (DSD)":"PCM",-1);
            if(targetMode<0 || mode<0) return false;
            modeChange=mode!=targetMode;
            qInfo("Macro: %s", modeChange?"mode change":"on-the-fly");
            return true;
        });
        step([this]{
            if(modeChange && playback!=0) {stopIssued=true;ci->stop();}
            else {busy=false;timeout.stop();QTimer::singleShot(0,this,[this]{sendNext();});}
        });
        queryState([this]{return !modeChange || playback==0;});
        step([this]{inputs.clear(); ci->getInputs();},[this]{return inputs.contains(macro.value("input").toString());});
        step([this]{ci->getTransport();},[this]{return seen;});
        step([this]{if(transport==5 && input==macro.value("input").toString()) {busy=false;timeout.stop();QTimer::singleShot(0,this,[this]{sendNext();});} else ci->setTransport(5,macro.value("input").toString());});
        step([this]{ci->getTransport();},[this]{return seen && transport==5 && input==macro.value("input").toString();});
        step([this]{if(modeChange) ci->setMode(targetMode); else {busy=false;timeout.stop();QTimer::singleShot(0,this,[this]{sendNext();});}});
        queryState([this]{return mode==targetMode;});
        step([this]{rates.clear();ci->getRates();},[this]{targetRate=rates.value(macro.value("rate").toInt(),-1);return targetRate>=0;});
        step([this]{filters.clear();ci->getFilters();},[this]{targetF1=filters.value(macro.value("filter_1x").toString(),-1);targetFn=filters.value(macro.value("filter_nx").toString(),-1);return targetF1>=0 && targetFn>=0;});
        step([this]{shapers.clear();ci->getShapers();},[this]{targetShaper=shapers.value(macro.value("shaper").toString(),-1);return targetShaper>=0;});
        step([this]{ci->setRate(targetRate);});
        step([this]{ci->setFilter(targetFn,targetF1);});
        step([this]{ci->setShaping(targetShaper);});
        step([this]{ci->matrixSetProfile(macro.value("matrix").toString());});
        queryState([this]{return (!modeChange || playback==0) && mode==targetMode && rate==targetRate && f1==targetF1 && fn==targetFn && shaping==targetShaper && matrix==macro.value("matrix").toString();});
        step([this]{if(modeChange && std::abs(volume-savedVolume)>=0.01) ci->volume(savedVolume); else {busy=false;timeout.stop();QTimer::singleShot(0,this,[this]{sendNext();});}});
        queryState([this]{return !modeChange || (std::abs(volume-savedVolume)<0.01 && playback==0);});
        // Resume only if explicitly enabled; first deployment defaults to stopped.
        if(config.value("resume_playback").toBool(false)) step([this]{if(stopIssued && originalPlayback==2) ci->play(); else {busy=false;timeout.stop();QTimer::singleShot(0,this,[this]{sendNext();});}});
        if(config.value("resume_playback").toBool(false)) queryState([this]{return playback>=0 && playback<=2;});
    }
    bool ready = false, busy = false, resetPending = false;
    std::vector<QSocketNotifier *> notifiers;

    void resetConnection() {
        ready = false; busy = false; pending.clear(); steps.clear(); macroActive=false; abortRequested=false; timeout.stop();
        clearMacroLEDs();
        playback=-1; refreshPlaybackLEDs();
        volumeKnown=false; refreshVolumeLEDs();
        if (resetPending) return;
        resetPending = true;
        QTimer::singleShot(0, this, [this] {
            if (ci) ci->disconnect(this); ci.reset(); resetPending = false; retry.start(2000);
        });
    }
    void connectHost() {
        ci = std::make_unique<clControlInterface>();
        connect(ci.get(), &clControlInterface::connected, this, [this] {
            ready = true; qInfo("HQPlayer connected");
            queryState([this]{return playback>=0 && playback<=2;});
            sendNext();
        });
        connect(ci.get(), &clControlInterface::disconnected, this, [this] {
            qWarning("HQPlayer disconnected"); resetConnection();
        });
        connect(ci.get(), &clControlInterface::error, this, [this](const QString &s) {
            qWarning() << s; resetConnection();
        });
        connect(ci.get(), &clControlInterface::endOfResponse, this, [this] {
            if (!busy || !ready) return;
            busy = false; timeout.stop();
            if(abortRequested || (validate && !validate())) {
                if(macroActive) {bool requested=pending.contains(63);fail(QStringLiteral("response verification or stop request"));if(requested && !pending.contains(63))pending.enqueue(63);}
                else {steps.clear();abortRequested=false;}
            }
            validate={};
            QTimer::singleShot(0, this, [this] { sendNext(); });
        });
        connect(ci.get(), &clControlInterface::transportResponse,this,[this](int t,QString v){transport=t;input=v;seen=true;});
        connect(ci.get(), &clControlInterface::stateResponse,this,[this](int st,int m,int,int a,int b,int sh,int r,double v,unsigned,unsigned,bool,bool,int,bool,bool,int,QString mx){playback=st;mode=m;f1=a;fn=b;shaping=sh;rate=r;volume=v;volumeKnown=ready && std::isfinite(v);matrix=mx;seen=true;refreshPlaybackLEDs();refreshVolumeLEDs();});
        connect(ci.get(), &clControlInterface::modesItem,this,[this](unsigned i,QString n,int){modes[n]=i;});
        connect(ci.get(), &clControlInterface::filtersItem,this,[this](unsigned i,QString n,int,unsigned,QString){filters[n]=i;});
        connect(ci.get(), &clControlInterface::shapersItem,this,[this](unsigned i,QString n,int){shapers[n]=i;});
        connect(ci.get(), &clControlInterface::ratesItem,this,[this](unsigned i,unsigned r){rates[r]=i;});
        connect(ci.get(), &clControlInterface::inputsItem,this,[this](QString n){inputs.append(n);});
        connect(ci.get(), &clControlInterface::response,this,[this](QString cmd,QString msg){if(!msg.isEmpty() && busy){qWarning()<<cmd<<msg;abortRequested=true;}});
        ci->connectToHost(host, config.value("port").toInt(4321));
        if (!ci->isConnected()) resetConnection();
    }
    void sendNext() {
        if (!ready || busy || !ci || !ci->isConnected()) return;
        if(!steps.isEmpty()){auto f=steps.dequeue();f();return;}
        if(macroActive){macroActive=false;stopIssued=false;completedMacroNote=activeMacroNote;activeMacroNote=-1;setButtonLED(completedMacroNote,true);qInfo("Macro completed");}
        if(pending.isEmpty())return;
        int v=pending.dequeue();
        if(v>=54 && v<=57) startMacro(v-53);
        else if(v==62){queryState([this]{return playback>=0 && playback<=2;});step([this]{if(playback==2)ci->pause();else ci->play();});queryState([this]{return playback>=0 && playback<=2;});}
        else if(v==63){step([this]{ci->stop();});queryState([this]{return playback==0;});}
        else if(v==64)step([this]{pulseLED(64);ci->previous();});
        else if(v==65)step([this]{pulseLED(65);ci->next();});
        else if(v>=VOLUME_LED_FIRST && v<VOLUME_LED_FIRST+VOLUME_LED_COUNT) {
            const double target = volumePresets[v-VOLUME_LED_FIRST];
            step([this,target]{ci->volume(target);});
            queryState([this]{return volumeKnown;});
        }
        else if(v==1 || v==-1) {
            step([this,v]{if(v==1) ci->volumeUp(); else ci->volumeDown();});
            queryState([this]{return volumeKnown;});
        }
        if(!steps.isEmpty())sendNext();
    }
    void accept(int v){
        if(v==63){pending.clear();steps.clear();if(macroActive){clearMacroLEDs();if(!busy)macroActive=false;}if(busy)abortRequested=true;pending.enqueue(63);}
        else if(!macroActive && pending.size()<16)pending.enqueue(v);
        sendNext();
    }

    void scan() {
        snd_seq_client_info_t *c; snd_seq_port_info_t *p;
        snd_seq_client_info_alloca(&c); snd_seq_port_info_alloca(&p);
        snd_seq_client_info_set_client(c, -1);
        while (snd_seq_query_next_client(seq, c) >= 0) {
            if (QString::fromUtf8(snd_seq_client_info_get_name(c)) != QStringLiteral("RME ARC")) continue;
            int client = snd_seq_client_info_get_client(c);
            snd_seq_port_info_set_client(p, client); snd_seq_port_info_set_port(p, -1);
            while (snd_seq_query_next_port(seq, p) >= 0) {
                unsigned caps = snd_seq_port_info_get_capability(p);
                if ((caps & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) != (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) continue;
                int src = snd_seq_port_info_get_port(p);
                if (sourceClient == client && sourcePort == src) return;
                if (sourceClient >= 0) {
                    if (ledConnected) {
                        setButtonLED(CONNECTION_LED_NOTE, false);
                        clearVolumeLEDs();
                        snd_seq_disconnect_to(seq, port, sourceClient, sourcePort);
                    }
                    snd_seq_disconnect_from(seq, port, sourceClient, sourcePort);
                }
                ledConnected = false;
                resetVolumeLEDCache();
                sourceClient = sourcePort = -1;
                if (snd_seq_connect_from(seq, port, client, src) >= 0) {
                    sourceClient = client; sourcePort = src;
                    int out = snd_seq_connect_to(seq, port, client, src);
                    ledConnected = out >= 0;
                    if (ledConnected) {
                        setButtonLED(CONNECTION_LED_NOTE, true);
                        qInfo("ARC MIDI output connected: %d:%d", client, src);
                    }
                    else qWarning("ARC MIDI output: %s", snd_strerror(out));
                    for(int n=54;n<=57;++n) setButtonLED(n,n==completedMacroNote);
                    refreshVolumeLEDs();
                    refreshPlaybackLEDs(); setButtonLED(64,false); setButtonLED(65,false);
                    qInfo("RME ARC connected: %d:%d", client, src); return;
                }
            }
        }
    }
    void drain() {
        snd_seq_event_t *e = nullptr;
        while (snd_seq_event_input(seq, &e) >= 0) {
            if (!e) break;
            if (e->source.client == SND_SEQ_CLIENT_SYSTEM && e->source.port == SND_SEQ_PORT_SYSTEM_ANNOUNCE) {
                if ((e->type == SND_SEQ_EVENT_CLIENT_EXIT && e->data.addr.client == sourceClient) ||
                    (e->type == SND_SEQ_EVENT_PORT_EXIT && e->data.addr.client == sourceClient && e->data.addr.port == sourcePort)) {
                    resetVolumeLEDCache();
                    ledConnected = false; sourceClient = sourcePort = -1; pending.clear(); qInfo("RME ARC disconnected");
                }
                if (e->type == SND_SEQ_EVENT_CLIENT_START || e->type == SND_SEQ_EVENT_PORT_START || e->type == SND_SEQ_EVENT_CLIENT_CHANGE || e->type == SND_SEQ_EVENT_PORT_CHANGE) scan();
            } else if (ready && e->source.client == sourceClient && e->source.port == sourcePort && e->type == SND_SEQ_EVENT_CONTROLLER && e->data.control.channel == 0 && e->data.control.param == 16) {
                int v = e->data.control.value;
                if(v==1 || v==65)accept(v==1?1:-1);
            }
            if(ready && e->source.client==sourceClient && e->source.port==sourcePort && e->type==SND_SEQ_EVENT_NOTEON && e->data.note.channel==0 && e->data.note.velocity>0){int n=e->data.note.note;if(n>=54&&n<=65)accept(n);}
            snd_seq_free_event(e); e = nullptr;
        }
    }
public:
    explicit ArcMidi(QJsonObject c) : host(c.value("host").toString("localhost")), config(std::move(c)) {
        const auto vp = config.value("volume_presets_db").toObject();
        for (int i=0; i<VOLUME_LED_COUNT; ++i) {
            const auto key = QStringLiteral("preset_%1").arg(i+1);
            if (vp.contains(key)) volumePresets[i] = vp.value(key).toDouble(std::nan(""));
        }
        retry.setSingleShot(true); timeout.setSingleShot(true);
        connect(&retry, &QTimer::timeout, this, [this] { connectHost(); });
        connect(&timeout, &QTimer::timeout, this, [this] { qWarning("HQPlayer response timeout"); resetConnection(); });
    }
    ~ArcMidi() override {
        setButtonLED(CONNECTION_LED_NOTE, false);
        clearVolumeLEDs();
        if (ci) ci->disconnect(this);
        ci.reset();
        for (auto *n : notifiers) delete n;
        if (seq) snd_seq_close(seq);
    }
    bool start() {
        for (int i=0; i<VOLUME_LED_COUNT; ++i) {
            if (!std::isfinite(volumePresets[i]) || volumePresets[i] > 0.0 ||
                (i>0 && volumePresets[i] <= volumePresets[i-1])) {
                qCritical("Invalid volume_presets_db configuration");
                return false;
            }
        }
        qInfo("Volume presets: %.2f / %.2f / %.2f / %.2f dB", volumePresets[0], volumePresets[1], volumePresets[2], volumePresets[3]);
        int rc = snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK);
        if (rc < 0) { qCritical("ALSA: %s", snd_strerror(rc)); return false; }
        snd_seq_set_client_name(seq, "ARC-HQPD");
        port = snd_seq_create_simple_port(seq, "MIDI input/output", SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE, SND_SEQ_PORT_TYPE_APPLICATION);
        if (port < 0) return false;
        rc = snd_seq_connect_from(seq, port, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
        if (rc < 0) { qCritical("ALSA announce: %s", snd_strerror(rc)); return false; }
        int count = snd_seq_poll_descriptors_count(seq, POLLIN);
        if (count <= 0) return false;
        std::vector<pollfd> fds(count);
        if (snd_seq_poll_descriptors(seq, fds.data(), count, POLLIN) != count) return false;
        for (const auto &fd : fds) {
            auto *n = new QSocketNotifier(fd.fd, QSocketNotifier::Read, this);
            notifiers.push_back(n);
            connect(n, &QSocketNotifier::activated, this, [this] { drain(); });
        }
        scan(); retry.start(0); return true;
    }
};

int main(int argc, char **argv) {
    // Block termination signals before Qt or any worker threads are created.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0) {
        qCritical("sigprocmask: %s", std::strerror(errno));
        return 1;
    }
    const int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd < 0) {
        qCritical("signalfd: %s", std::strerror(errno));
        return 1;
    }
    // QFile owns the descriptor and closes it on every exit path.
    QCoreApplication app(argc, argv);
    QFile signalFile;
    if (!signalFile.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        qCritical("Cannot adopt signal descriptor");
        return 1;
    }
    QSocketNotifier signalNotifier(fd, QSocketNotifier::Read);
    QObject::connect(&signalNotifier, &QSocketNotifier::activated, &app, [&] {
        signalfd_siginfo info{};
        ssize_t n;
        do { n = ::read(fd, &info, sizeof(info)); } while (n < 0 && errno == EINTR);
        if (n == sizeof(info)) {
            signalNotifier.setEnabled(false);
            qInfo("Graceful shutdown: signal %u", info.ssi_signo);
            app.quit();
        }
    });
    QFile file(app.arguments().value(1, QStringLiteral("/etc/arc-hqpd.json")));
    if(!file.open(QIODevice::ReadOnly)){qCritical()<<file.errorString();return 1;}
    QJsonParseError err; auto doc=QJsonDocument::fromJson(file.readAll(),&err);
    if(err.error!=QJsonParseError::NoError || !doc.isObject()){qCritical()<<err.errorString();return 1;}
    ArcMidi midi(doc.object());
    if (!midi.start()) return 1;
    return app.exec();
}
