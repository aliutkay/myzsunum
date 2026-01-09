// udp_worker_context.h
#pragma once
#include <QObject>
#include <QTimer>
#include "udp_reader.h"
#include "entity_rate_meter.h"

class UdpWorkerContext : public QObject {
    Q_OBJECT
public:
    explicit UdpWorkerContext(quint16 port,
                              const QVector<int>& windowsMs,
                              int minSamples,
                              int printEveryMs = 1000,   // ✅ konsol basma aralığı
                              QObject* parent=nullptr)
        : QObject(parent), m_port(port), m_printEveryMs(printEveryMs)
    {
        m_reader = new UdpReader(this);
        m_meter  = new EntityRateMeter(windowsMs, minSamples, this);

        connect(m_reader, &UdpReader::datagramReceived,
                m_meter,  &EntityRateMeter::onDatagram,
                Qt::DirectConnection);

        // ✅ Meter çıktısını cache'le
        connect(m_meter,  &EntityRateMeter::reportReady,
                this,     &UdpWorkerContext::onReportReady,
                Qt::DirectConnection);

        connect(m_reader, &UdpReader::errorOccurred,
                this,     &UdpWorkerContext::errorOccurred,
                Qt::DirectConnection);

        // ✅ Print timer
        m_printTimer = new QTimer(this);
        m_printTimer->setInterval(m_printEveryMs);
        connect(m_printTimer, &QTimer::timeout, this, &UdpWorkerContext::flushReport);
    }

public slots:
    void start() {
        m_meter->start();
        m_reader->start(m_port);
        m_printTimer->start();
    }

    void stop() {
        m_printTimer->stop();
        m_reader->stop();
        m_meter->stop();
    }

signals:
    void reportReady(const QString& reportText, quint64 badPackets);
    void errorOccurred(const QString& msg);

private slots:
    void onReportReady(const QString& reportText, quint64 badPackets) {
        m_lastReport = reportText;
        m_lastBad = badPackets;
        m_hasReport = true;
    }

    void flushReport() {
        if (!m_hasReport) return;
        emit reportReady(m_lastReport, m_lastBad);
        m_hasReport = false; // istersen false, istersen true bırak (son rapor hep basılsın)
    }

private:
    quint16 m_port;
    int m_printEveryMs;

    UdpReader* m_reader = nullptr;
    EntityRateMeter* m_meter = nullptr;

    QTimer* m_printTimer = nullptr;

    QString m_lastReport;
    quint64 m_lastBad = 0;
    bool m_hasReport = false;
};

// entity_rate_meter.h
#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QByteArray>
#include <QtEndian>

#include <QVector>
#include <QString>
#include <algorithm>
#include <deque>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    // windowsMs: örn {100, 1000, 10000}
    // minSamples: örn 5  (pencere seçimi için minimum doğrulama sayısı)
    explicit EntityRateMeter(const QVector<int>& windowsMs,
                             int minSamples = 5,
                             QObject* parent=nullptr)
        : QObject(parent),
          m_minSamples(std::max(1, minSamples))
    {
        setWindows(windowsMs);
    }

public slots:
    void start() {
        if (m_timer) return;

        if (m_windowsMs.isEmpty()) {
            m_minWindowMs = 1000;
            m_maxWindowMs = 1000;
        }

        m_timer = new QTimer(this);
        m_timer->setInterval(m_minWindowMs); // ✅ en küçük pencereye göre refresh
        connect(m_timer, &QTimer::timeout, this, &EntityRateMeter::onTick);

        m_clock.start();
        m_timer->start();
    }

    void stop() {
        if (!m_timer) return;
        m_timer->stop();
        m_timer->deleteLater();
        m_timer = nullptr;
    }

    // Program açılışında değiştirmek istersen
    void setWindows(const QVector<int>& windowsMs) {
        m_windowsMs = windowsMs;

        // temizle + sırala + pozitif tut
        m_windowsMs.erase(std::remove_if(m_windowsMs.begin(), m_windowsMs.end(),
                                         [](int v){ return v <= 0; }),
                          m_windowsMs.end());
        std::sort(m_windowsMs.begin(), m_windowsMs.end());
        m_windowsMs.erase(std::unique(m_windowsMs.begin(), m_windowsMs.end()), m_windowsMs.end());

        if (!m_windowsMs.isEmpty()) {
            m_minWindowMs = m_windowsMs.front();
            m_maxWindowMs = m_windowsMs.back();
        }

        if (m_timer) m_timer->setInterval(m_minWindowMs);
    }

    void setMinSamples(int minSamples) {
        m_minSamples = std::max(1, minSamples);
    }

    // UdpReader::datagramReceived buraya bağlanacak
    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) { m_badPackets++; return; }

        const qint64 nowMs = nowMillis();
        auto& st = m_entities[entityId];

        // instant: son iki sinyal arası süre
        if (st.hasLast) {
            st.lastIntervalMs = nowMs - st.lastArrivalMs;
            if (st.lastIntervalMs < 0) st.lastIntervalMs = 0;
        } else {
            st.hasLast = true;
        }
        st.lastArrivalMs = nowMs;

        // avg için timestamp listesi (max pencereye göre buda)
        st.arrivalsMs.push_back(nowMs);
        trimOld(st, nowMs);
    }

signals:
    // Hazır formatlı çıktıyı main ekrana basabilir
    void reportReady(const QString& reportText, quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowMs = nowMillis();

        // pencere -> satırlar
        QHash<int, QVector<QString>> linesByWindow;
        for (int w : m_windowsMs) linesByWindow.insert(w, {});
        QVector<QString> noWindowLines;

        QList<quint16> ids = m_entities.keys();
        std::sort(ids.begin(), ids.end());

        for (quint16 id : ids) {
            auto& st = m_entities[id];

            // Instant Hz
            double instHz = 0.0;
            bool hasInstant = false;
            if (st.hasLast && st.lastIntervalMs > 0) {
                instHz = 1000.0 / double(st.lastIntervalMs);
                hasInstant = true;
            } else if (st.hasLast && st.lastIntervalMs == 0) {
                instHz = 0.0;
                hasInstant = true;
            }

            // periyot (ms) = lastIntervalMs
            const qint64 periodMs = (st.hasLast ? st.lastIntervalMs : -1);

            // ✅ Yeni kural: requiredMs = minSamples * periodMs
            const int assignedWindow = pickWindowByMinSamples(periodMs, m_minSamples);

            if (assignedWindow <= 0) {
                // Hiçbir pencereye uymuyor (veya period bilinmiyor)
                if (hasInstant) {
                    noWindowLines.push_back(
                        QString("Entity %1 | inst=%2 Hz | period=%3ms | need=%4 samples")
                            .arg(id)
                            .arg(instHz, 0, 'f', 3)
                            .arg(periodMs)
                            .arg(m_minSamples)
                    );
                } else {
                    noWindowLines.push_back(
                        QString("Entity %1 | inst=NA | need=%2 samples")
                            .arg(id)
                            .arg(m_minSamples)
                    );
                }
                continue;
            }

            // Average: now-window -> kaç paket var / window_s
            const int countInWin = countWithinWindow(st, nowMs, assignedWindow);
            const double avgHz = (double(countInWin) / (double(assignedWindow) / 1000.0));

            linesByWindow[assignedWindow].push_back(
                QString("Entity %1 | inst=%2 Hz | avg(%3ms)=%4 Hz | N=%5 | period=%6ms | need=%7")
                    .arg(id)
                    .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                    .arg(assignedWindow)
                    .arg(QString::number(avgHz, 'f', 3))
                    .arg(countInWin)
                    .arg(periodMs)
                    .arg(m_minSamples)
            );
        }

        // Rapor
        QString out;
        out += "\n================ RATE REPORT ================\n";
        out += QString("Refresh: %1 ms (min window) | minSamples=%2\n").arg(m_minWindowMs).arg(m_minSamples);

        for (int w : m_windowsMs) {
            out += "\n--------------------------------------------\n";
            out += QString("WINDOW %1 ms\n").arg(w);
            out += "--------------------------------------------\n";

            const auto& lines = linesByWindow[w];
            if (lines.isEmpty()) out += "(no entities assigned)\n";
            else for (const auto& s : lines) out += s + "\n";
        }

        out += "\n--------------------------------------------\n";
        out += "NO SUITABLE WINDOW (instant only)\n";
        out += "--------------------------------------------\n";
        if (noWindowLines.isEmpty()) out += "(none)\n";
        else for (const auto& s : noWindowLines) out += s + "\n";

        out += "============================================\n";

        emit reportReady(out, m_badPackets);
        m_badPackets = 0;
    }

private:
    struct EntityState {
        bool   hasLast = false;
        qint64 lastArrivalMs = 0;
        qint64 lastIntervalMs = -1;
        std::deque<qint64> arrivalsMs;
    };

private:
    qint64 nowMillis() const {
        return m_clock.isValid() ? m_clock.elapsed() : 0;
    }

    void trimOld(EntityState& st, qint64 nowMs) {
        if (m_maxWindowMs <= 0) return;
        const qint64 cutoff = nowMs - m_maxWindowMs;
        while (!st.arrivalsMs.empty() && st.arrivalsMs.front() < cutoff) {
            st.arrivalsMs.pop_front();
        }
    }

    int countWithinWindow(const EntityState& st, qint64 nowMs, int windowMs) const {
        const qint64 cutoff = nowMs - windowMs;
        int c = 0;
        for (auto it = st.arrivalsMs.rbegin(); it != st.arrivalsMs.rend(); ++it) {
            if (*it < cutoff) break;
            ++c;
        }
        return c;
    }

    // ✅ periodMs ve minSamples'a göre pencere seç:
    // requiredMs = minSamples * periodMs
    // requiredMs'den BÜYÜK olan en küçük pencere
    int pickWindowByMinSamples(qint64 periodMs, int minSamples) const {
        if (periodMs <= 0) return 0; // period yoksa ya da 0 ise pencere seçme

        // overflow güvenliği için long double
        const long double requiredMsLd = (long double)periodMs * (long double)minSamples;
        const qint64 requiredMs = (requiredMsLd > (long double)LLONG_MAX) ? LLONG_MAX : (qint64)requiredMsLd;

        for (int w : m_windowsMs) {
            if ((qint64)w > requiredMs) return w; // ✅ strict >
        }
        return 0;
    }

private:
    // ✅ PROTOKOL: DEĞİŞTİRMEDİM
    quint16 extractEntityId(const QByteArray& payload, bool* ok) const {
        if (payload.size() < 2) { if (ok) *ok=false; return 0; }
        const uchar* p = reinterpret_cast<const uchar*>(payload.constData());
        const quint16 id = qFromBigEndian<quint16>(p);
        if (ok) *ok=true;
        return id;
    }

private:
    QVector<int> m_windowsMs;
    int m_minWindowMs = 1000;
    int m_maxWindowMs = 1000;

    int m_minSamples = 5; // ✅ user giriyor

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityState> m_entities;
    quint64 m_badPackets = 0;
};

// udp_worker_context.h
#pragma once
#include <QObject>
#include "udp_reader.h"
#include "entity_rate_meter.h"

class UdpWorkerContext : public QObject {
    Q_OBJECT
public:
    explicit UdpWorkerContext(quint16 port,
                              const QVector<int>& windowsMs,
                              int minSamples,
                              QObject* parent=nullptr)
        : QObject(parent), m_port(port)
    {
        m_reader = new UdpReader(this);
        m_meter  = new EntityRateMeter(windowsMs, minSamples, this);

        // UDP -> Meter
        connect(m_reader, &UdpReader::datagramReceived,
                m_meter,  &EntityRateMeter::onDatagram,
                Qt::DirectConnection);

        // Meter -> Context (forward)
        connect(m_meter, &EntityRateMeter::reportReady,
                this,     &UdpWorkerContext::reportReady,
                Qt::DirectConnection);

        connect(m_reader, &UdpReader::errorOccurred,
                this,     &UdpWorkerContext::errorOccurred,
                Qt::DirectConnection);
    }

public slots:
    void start() {
        m_meter->start();
        m_reader->start(m_port);
    }

    void stop() {
        m_reader->stop();
        m_meter->stop();
    }

signals:
    void reportReady(const QString& reportText, quint64 badPackets);
    void errorOccurred(const QString& msg);

private:
    quint16 m_port;
    UdpReader* m_reader = nullptr;
    EntityRateMeter* m_meter = nullptr;
};

#include <QCoreApplication>
#include <QThread>
#include <QDebug>
#include <QMetaObject>
#include <QStringList>
#include <algorithm>

#include "udp_worker_context.h"

// Arg parse yardımcıları
static QVector<int> defaultWindows() {
    return QVector<int>{100, 1000, 10000};
}

static void parseArgs(int argc, char* argv[], int& minSamples, QVector<int>& windows) {
    minSamples = 5;
    windows = defaultWindows();

    // Beklenen: app.exe <minSamples> <w1> <w2> ...
    // Ör: app.exe 5 100 1000 10000
    if (argc >= 3) {
        bool ok0 = false;
        const int ms = QString::fromLocal8Bit(argv[1]).toInt(&ok0);
        if (ok0 && ms > 0) minSamples = ms;

        QVector<int> w;
        for (int i = 2; i < argc; ++i) {
            bool ok = false;
            const int val = QString::fromLocal8Bit(argv[i]).toInt(&ok);
            if (ok && val > 0) w.push_back(val);
        }
        if (!w.isEmpty()) windows = w;
    }

    // sırala + unique
    std::sort(windows.begin(), windows.end());
    windows.erase(std::unique(windows.begin(), windows.end()), windows.end());
}

int main(int argc, char *argv[]) {
    QCoreApplication a(argc, argv);

    const quint16 port = 5000;

    int minSamples = 5;
    QVector<int> windows;
    parseArgs(argc, argv, minSamples, windows);

    qDebug().noquote() << "Starting UDP rate monitor on port" << port
                       << "| minSamples=" << minSamples
                       << "| windowsMs=" << [&](){
                            QString s;
                            for (int i=0;i<windows.size();++i){
                                if (i) s += ",";
                                s += QString::number(windows[i]);
                            }
                            return s;
                          }();

    auto* th  = new QThread(&a);

    // ctx worker thread üzerinde yaşayacak
    auto* ctx = new UdpWorkerContext(port, windows, minSamples);
    ctx->moveToThread(th);

    QObject::connect(th, &QThread::started,
                     ctx, &UdpWorkerContext::start,
                     Qt::QueuedConnection);

    // raporu ekrana bas
    QObject::connect(ctx, &UdpWorkerContext::reportReady,
                     [](const QString& reportText, quint64 badPkts){
        Q_UNUSED(badPkts);
        qDebug().noquote() << reportText;
    });

    QObject::connect(ctx, &UdpWorkerContext::errorOccurred,
                     [](const QString& msg){
        qWarning().noquote() << msg;
    });

    QObject::connect(th, &QThread::finished,
                     ctx, &QObject::deleteLater);

    QObject::connect(&a, &QCoreApplication::aboutToQuit, [&](){
        // worker içindeki stop'u güvenli çağır
        QMetaObject::invokeMethod(ctx, "stop", Qt::BlockingQueuedConnection);
        th->quit();
        th->wait();
    });

    th->start();
    return a.exec();
}

