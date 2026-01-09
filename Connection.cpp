#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QByteArray>
#include <QtEndian>
#include <QVector>
#include <QtGlobal>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    struct Rates {
        double instHz = 0.0;   // son K aralık ortalamasından
        double avgHz  = 0.0;   // ilk->son toplam süreden
        quint64 count = 0;     // toplam paket sayısı
        quint64 bad   = 0;     // bu entity için istersen ayrı da tutulabilir (şimdilik global var)
    };
    Q_DECLARE_METATYPE(EntityRateMeter::Rates)

    explicit EntityRateMeter(int printEveryMs = 1000,
                             int instWindowIntervals = 5, // K: "son paketler" kaç aralık?
                             QObject* parent=nullptr)
        : QObject(parent),
          m_printEveryMs(printEveryMs),
          m_instK(qMax(1, instWindowIntervals))
    {}

public slots:
    void start() {
        if (m_timer) return;

        // Rates sinyali queued connection ile başka threade gidecekse metatype gerekebilir:
        qRegisterMetaType<QHash<quint16, Rates>>("QHash<quint16, EntityRateMeter::Rates>");

        m_timer = new QTimer(this);
        m_timer->setInterval(m_printEveryMs);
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

    // UdpReader::datagramReceived buraya bağlanacak
    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) { m_badPackets++; return; }

        const qint64 nowNs = nowNanos();

        auto& st = m_stats[entityId];
        if (st.count == 0) {
            st.firstNs = nowNs;
            st.lastNs  = nowNs;
            st.lastArrivalNs = nowNs;
            st.count = 1;
            st.instHz = 0.0;
            st.avgHz  = 0.0;
            return;
        }

        // inter-arrival dt
        const qint64 dtNs = nowNs - st.lastArrivalNs;
        st.lastArrivalNs = nowNs;

        if (dtNs > 0) {
            // son K aralığı tut
            st.lastIntervalsNs.push_back(dtNs);
            if (st.lastIntervalsNs.size() > m_instK)
                st.lastIntervalsNs.pop_front();
        }

        st.count++;
        st.lastNs = nowNs;

        // Anlık Hz: son K dt ortalaması
        st.instHz = computeInstHz(st.lastIntervalsNs);

        // Ortalama Hz: (count-1) / (last-first)
        st.avgHz = computeAvgHz(st.count, st.firstNs, st.lastNs);
    }

signals:
    // saniyede 1 basılacak toplu çıktı
    void ratesUpdated(const QHash<quint16, Rates>& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        // Burada hesap tekrar yapılmıyor; onDatagram güncelliyor.
        // İstersen tick anında da recompute edebilirsin ama gerek yok.
        QHash<quint16, Rates> out;

        for (auto it = m_stats.begin(); it != m_stats.end(); ++it) {
            Rates r;
            r.instHz = it.value().instHz;
            r.avgHz  = it.value().avgHz;
            r.count  = it.value().count;
            out.insert(it.key(), r);
        }

        emit ratesUpdated(out, m_printEveryMs, m_badPackets);
        m_badPackets = 0;
    }

private:
    struct EntityStats {
        quint64 count = 0;

        qint64 firstNs = 0;
        qint64 lastNs  = 0;

        qint64 lastArrivalNs = 0;

        // son K inter-arrival süreleri
        QVector<qint64> lastIntervalsNs; // küçük olduğu için QVector yeter
        double instHz = 0.0;
        double avgHz  = 0.0;
    };

private:
    qint64 nowNanos() const {
        // QElapsedTimer ns çözünürlük sağlar (platforma bağlı ama yeterince iyi)
        return m_clock.nsecsElapsed();
    }

    static double computeInstHz(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0.0;

        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;

        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0.0;

        const long double hz = 1.0e9L / meanNs;
        return (double)hz;
    }

    static double computeAvgHz(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0.0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0.0;

        const long double durSec = (long double)durNs / 1.0e9L;
        const long double hz = (long double)(count - 1) / durSec;
        return (double)hz;
    }

    // ✅ BURASI SENİN PROTOKOLÜNE GÖRE AYARLANACAK
    // Şimdilik varsayım: entityId, payload’ın ilk 2 byte’ı (big-endian)
    quint16 extractEntityId(const QByteArray& payload, bool* ok) const {
        if (payload.size() < 2) { if (ok) *ok=false; return 0; }
        const uchar* p = reinterpret_cast<const uchar*>(payload.constData());
        const quint16 id = qFromBigEndian<quint16>(p);
        if (ok) *ok=true;
        return id;
    }

private:
    int m_printEveryMs;
    int m_instK;

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityStats> m_stats;
    quint64 m_badPackets = 0;
};

// udp_reader.h
#pragma once
#include <QObject>
#include <QUdpSocket>
#include <QNetworkDatagram>

class UdpReader : public QObject {
    Q_OBJECT
public:
    explicit UdpReader(QObject* parent=nullptr) : QObject(parent) {}

public slots:
    void start(quint16 port) {
        if (m_sock) return;

        m_sock = new QUdpSocket(this);
        const bool ok = m_sock->bind(QHostAddress::AnyIPv4, port,
                                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint);
        if (!ok) {
            emit errorOccurred(QString("Bind failed on port %1: %2").arg(port).arg(m_sock->errorString()));
            m_sock->deleteLater(); m_sock=nullptr;
            return;
        }

        connect(m_sock, &QUdpSocket::readyRead, this, &UdpReader::onReadyRead);
        emit started(port);
    }

    void stop() {
        if (!m_sock) return;
        m_sock->close();
        m_sock->deleteLater();
        m_sock=nullptr;
        emit stopped();
    }

signals:
    void datagramReceived(const QByteArray& payload);
    void started(quint16 port);
    void stopped();
    void errorOccurred(const QString& msg);

private slots:
    void onReadyRead() {
        while (m_sock && m_sock->hasPendingDatagrams()) {
            QNetworkDatagram dg = m_sock->receiveDatagram();
            emit datagramReceived(dg.data());
        }
    }

private:
    QUdpSocket* m_sock = nullptr;
};

// entity_rate_meter.h
#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QByteArray>
#include <QtEndian>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(int windowMs=1000, QObject* parent=nullptr)
        : QObject(parent), m_windowMs(windowMs) {}

public slots:
    void start() {
        if (m_timer) return;
        m_timer = new QTimer(this);
        m_timer->setInterval(m_windowMs);
        connect(m_timer, &QTimer::timeout, this, &EntityRateMeter::onTick);
        m_elapsed.start();
        m_timer->start();
    }

    void stop() {
        if (!m_timer) return;
        m_timer->stop();
        m_timer->deleteLater();
        m_timer = nullptr;
    }

    // UdpReader::datagramReceived buraya bağlanacak
    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) {
            m_badPackets++;
            return;
        }
        m_counts[entityId] += 1;
    }

signals:
    // Tek seferde tüm entity rate’lerini yolla
    void ratesUpdated(const QHash<quint16, double>& hzByEntity,
                      qint64 windowMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        const qint64 ms = m_elapsed.restart();
        if (ms <= 0) return;

        QHash<quint16, double> hz;
        const double seconds = ms / 1000.0;

        for (auto it = m_counts.begin(); it != m_counts.end(); ++it) {
            hz.insert(it.key(), it.value() / seconds);
        }

        // bir sonraki pencere için sıfırla
        for (auto it = m_counts.begin(); it != m_counts.end(); ++it) it.value() = 0;

        emit ratesUpdated(hz, ms, m_badPackets);
        m_badPackets = 0;
    }

private:
    // ✅ BURASI SENİN PROTOKOLÜNE GÖRE AYARLANACAK
    // Varsayım: entityId, payload’ın ilk 2 byte’ı (big-endian)
    quint16 extractEntityId(const QByteArray& payload, bool* ok) const {
        if (payload.size() < 2) { if (ok) *ok=false; return 0; }

        // Big-endian 16-bit:
        const uchar* p = reinterpret_cast<const uchar*>(payload.constData());
        const quint16 id = qFromBigEndian<quint16>(p);

        if (ok) *ok=true;
        return id;
    }

private:
    int m_windowMs;
    QTimer* m_timer = nullptr;
    QElapsedTimer m_elapsed;

    QHash<quint16, quint64> m_counts;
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
    explicit UdpWorkerContext(quint16 port, int windowMs=1000, QObject* parent=nullptr)
        : QObject(parent), m_port(port)
    {
        m_reader = new UdpReader(this);
        m_meter  = new EntityRateMeter(windowMs, this);

        connect(m_reader, &UdpReader::datagramReceived, m_meter, &EntityRateMeter::onDatagram);
        connect(m_meter, &EntityRateMeter::ratesUpdated, this, &UdpWorkerContext::ratesUpdated);
        connect(m_reader, &UdpReader::errorOccurred, this, &UdpWorkerContext::errorOccurred);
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
    void ratesUpdated(const QHash<quint16, double>& hzByEntity, qint64 windowMs, quint64 badPackets);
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
#include "udp_worker_context.h"

static void printRates(const QHash<quint16, double>& hzByEntity, qint64 windowMs, quint64 badPkts) {
    // Aynı anda yazdırma: tek blok halinde bas
    qDebug().noquote() << "\n=== Rates (" << windowMs << "ms) bad=" << badPkts << "===";

    QList<quint16> keys = hzByEntity.keys();
    std::sort(keys.begin(), keys.end());

    for (quint16 id : keys) {
        qDebug() << "Entity" << id << ":" << hzByEntity.value(id) << "pkts/s";
    }
}

int main(int argc, char *argv[]) {
    QCoreApplication a(argc, argv);

    const quint16 port = 5000;

    auto* th  = new QThread(&a);
    auto* ctx = new UdpWorkerContext(port, 1000);
    ctx->moveToThread(th);

    QObject::connect(th, &QThread::started, ctx, &UdpWorkerContext::start, Qt::QueuedConnection);

    QObject::connect(ctx, &UdpWorkerContext::ratesUpdated,
                     [](const QHash<quint16,double>& hzByEntity, qint64 windowMs, quint64 badPkts){
        printRates(hzByEntity, windowMs, badPkts);
    });

    QObject::connect(ctx, &UdpWorkerContext::errorOccurred,
                     [](const QString& msg){ qWarning() << msg; });

    QObject::connect(th, &QThread::finished, ctx, &QObject::deleteLater);

    QObject::connect(&a, &QCoreApplication::aboutToQuit, [&](){
        QMetaObject::invokeMethod(ctx, "stop", Qt::BlockingQueuedConnection);
        th->quit();
        th->wait();
    });

    th->start();
    return a.exec();
}

