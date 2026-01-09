// entity_rate_meter.h  (FULL MERGED FINAL)
// - instHz: last K inter-arrival mean (K can be 1 for "true instant")
// - avgHz : since first packet
// - movHz : adaptive moving average over a time window tied to timeout (window = windowFactor * timeoutMs)
// - active/passive: based on adaptive timeout per entity (computed from both instPeriod and avgPeriod)

#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QByteArray>
#include <QtEndian>
#include <QVector>
#include <QList>
#include <QtGlobal>

// -------------------- Types (GLOBAL SCOPE) --------------------
struct EntityRates {
    double instHz = 0.0;      // 1 / mean(dt) over last K intervals
    double movHz  = 0.0;      // moving avg over adaptive time window (based on timeoutMs)
    double avgHz  = 0.0;      // (count-1) / totalDuration since first packet
    quint64 count = 0;

    bool   active = false;    // ageMs <= timeoutMs
    qint64 staleMs = 0;       // ms since last packet
    qint64 timeoutMs = 0;     // adaptive timeout used for active decision
};

using EntityRatesById = QHash<quint16, EntityRates>;

// Hide commas in template args from macros by using alias above
Q_DECLARE_METATYPE(EntityRates)
Q_DECLARE_METATYPE(EntityRatesById)

// -------------------- EntityRateMeter --------------------
class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(
        int    printEveryMs        = 1000,   // emit ratesUpdated every N ms
        int    instWindowIntervals = 5,      // K: last K intervals for instHz
        double timeoutFactor       = 3.0,    // timeout = factor * estPeriod
        int    minTimeoutMs        = 200,    // clamp lower bound
        int    maxTimeoutMs        = 10000,  // clamp upper bound
        double windowFactor        = 1.0,    // moving window = windowFactor * timeoutMs
        QObject* parent=nullptr
    )
        : QObject(parent),
          m_printEveryMs(printEveryMs),
          m_instK(qMax(1, instWindowIntervals)),
          m_timeoutFactor(timeoutFactor),
          m_minTimeoutMs(minTimeoutMs),
          m_maxTimeoutMs(maxTimeoutMs),
          m_windowFactor(windowFactor)
    {}

public slots:
    void start() {
        if (m_timer) return;

        // Helpful for queued connections across threads
        qRegisterMetaType<EntityRates>("EntityRates");
        qRegisterMetaType<EntityRatesById>("EntityRatesById");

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

    // Connect UdpReader::datagramReceived(QByteArray) to here
    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) { m_badPackets++; return; }

        const qint64 nowNs = nowNanos();
        auto& st = m_stats[entityId];

        // First packet
        if (st.count == 0) {
            st.firstNs = nowNs;
            st.lastNs  = nowNs;
            st.lastArrivalNs = nowNs;
            st.count = 1;

            st.instHz = 0.0;
            st.movHz  = 0.0;
            st.avgHz  = 0.0;

            st.instPeriodMs = 0;
            st.avgPeriodMs  = 0;
            st.estPeriodMs  = 0;

            st.timeoutMs = m_minTimeoutMs;

            // Moving window timestamps
            st.arrivalsNs.clear();
            st.arrivalsNs.push_back(nowNs);
            return;
        }

        // inter-arrival
        const qint64 dtNs = nowNs - st.lastArrivalNs;
        st.lastArrivalNs = nowNs;

        if (dtNs > 0) {
            st.lastIntervalsNs.push_back(dtNs);
            if (st.lastIntervalsNs.size() > m_instK)
                st.lastIntervalsNs.remove(0); // pop_front
        }

        st.count++;
        st.lastNs = nowNs;

        // Rates
        st.instHz = computeInstHz(st.lastIntervalsNs);
        st.avgHz  = computeAvgHz(st.count, st.firstNs, st.lastNs);

        // Period estimates
        st.instPeriodMs = estimateInstPeriodMs(st.lastIntervalsNs);
        st.avgPeriodMs  = estimateAvgPeriodMs(st.count, st.firstNs, st.lastNs);

        // Combine (safe): use larger period => timeout doesn't shrink too aggressively
        st.estPeriodMs = (st.instPeriodMs > 0 && st.avgPeriodMs > 0)
                         ? qMax(st.instPeriodMs, st.avgPeriodMs)
                         : (st.instPeriodMs > 0 ? st.instPeriodMs : st.avgPeriodMs);

        // Adaptive timeout
        st.timeoutMs = computeAdaptiveTimeoutMs(st.estPeriodMs,
                                               m_timeoutFactor,
                                               m_minTimeoutMs,
                                               m_maxTimeoutMs);

        // Adaptive moving window based on timeout
        updateMovingWindowAndHz(st, nowNs);
    }

signals:
    void ratesUpdated(const EntityRatesById& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowNs = nowNanos();

        EntityRatesById out;
        out.reserve(m_stats.size());

        for (auto it = m_stats.begin(); it != m_stats.end(); ++it) {
            const quint16 id = it.key();
            const auto& st = it.value();

            EntityRates r;
            r.instHz = st.instHz;
            r.movHz  = st.movHz;
            r.avgHz  = st.avgHz;
            r.count  = st.count;

            const qint64 ageNs = (st.count > 0) ? (nowNs - st.lastArrivalNs) : 0;
            const qint64 ageMs = (ageNs > 0) ? (ageNs / 1000000) : 0;

            r.staleMs = ageMs;

            const qint64 tmo = (st.timeoutMs > 0) ? st.timeoutMs : m_minTimeoutMs;
            r.timeoutMs = tmo;

            r.active = (st.count > 0) && (ageMs <= tmo);

            out.insert(id, r);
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

        QVector<qint64> lastIntervalsNs; // last K inter-arrival durations (ns)

        double instHz = 0.0;
        double movHz  = 0.0;
        double avgHz  = 0.0;

        qint64 instPeriodMs = 0;
        qint64 avgPeriodMs  = 0;
        qint64 estPeriodMs  = 0;
        qint64 timeoutMs    = 0;

        QList<qint64> arrivalsNs; // timestamps in last adaptive window
    };

    // -------------------- Time --------------------
    qint64 nowNanos() const {
        return m_clock.nsecsElapsed();
    }

    // -------------------- Rate helpers --------------------
    static double computeInstHz(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0.0;
        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;
        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0.0;
        return (double)(1.0e9L / meanNs);
    }

    static double computeAvgHz(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0.0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0.0;
        const long double durSec = (long double)durNs / 1.0e9L;
        return (double)((long double)(count - 1) / durSec);
    }

    static double computeWindowHzFromTimestamps(const QList<qint64>& ts) {
        if (ts.size() < 2) return 0.0;
        const qint64 durNs = ts.back() - ts.front();
        if (durNs <= 0) return 0.0;
        const long double durSec = (long double)durNs / 1.0e9L;
        return (double)((long double)(ts.size() - 1) / durSec);
    }

    // -------------------- Period helpers --------------------
    static qint64 estimateInstPeriodMs(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0;
        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;
        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0;
        return (qint64)(meanNs / 1.0e6L); // ns -> ms
    }

    static qint64 estimateAvgPeriodMs(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0;

        // avgPeriod = totalDuration / (count-1)
        const long double meanNs = (long double)durNs / (long double)(count - 1);
        return (qint64)(meanNs / 1.0e6L);
    }

    static qint64 computeAdaptiveTimeoutMs(qint64 periodMs,
                                          double factor,
                                          qint64 minTimeoutMs,
                                          qint64 maxTimeoutMs)
    {
        if (periodMs <= 0) return minTimeoutMs;

        const long double t = (long double)periodMs * (long double)factor;
        qint64 timeout = (qint64)(t + 0.5L); // round

        if (timeout < minTimeoutMs) timeout = minTimeoutMs;
        if (timeout > maxTimeoutMs) timeout = maxTimeoutMs;
        return timeout;
    }

    void updateMovingWindowAndHz(EntityStats& st, qint64 nowNs) {
        // Window size tied to timeoutMs (and optionally scaled)
        const qint64 baseTmoMs = (st.timeoutMs > 0) ? st.timeoutMs : m_minTimeoutMs;

        // Avoid silly window sizes:
        // - at least minTimeoutMs
        // - at most maxTimeoutMs * some factor (we reuse maxTimeoutMs as hard clamp)
        qint64 Wms = (qint64)((long double)baseTmoMs * (long double)m_windowFactor + 0.5L);
        if (Wms < m_minTimeoutMs) Wms = m_minTimeoutMs;
        if (Wms > m_maxTimeoutMs) Wms = m_maxTimeoutMs;

        const qint64 Wns = Wms * 1000000LL;
        const qint64 cutoff = nowNs - Wns;

        st.arrivalsNs.push_back(nowNs);

        // Drop old timestamps outside the window
        while (!st.arrivalsNs.isEmpty() && st.arrivalsNs.front() < cutoff) {
            st.arrivalsNs.pop_front();
        }

        st.movHz = computeWindowHzFromTimestamps(st.arrivalsNs);
    }

    // -------------------- Entity ID extraction --------------------
    // ✅ Adjust this to your protocol.
    // Current default: entityId is first 2 bytes big-endian.
    // If your entity id is at bytes 17-18 (0-index offset 16):
    //   if(payload.size() < 18) fail;
    //   id = qFromBigEndian<quint16>((uchar*)payload.constData() + 16);
    quint16 extractEntityId(const QByteArray& payload, bool* ok) const {
        if (payload.size() < 2) { if (ok) *ok=false; return 0; }
        const uchar* p = reinterpret_cast<const uchar*>(payload.constData());
        const quint16 id = qFromBigEndian<quint16>(p);
        if (ok) *ok=true;
        return id;
    }

private:
    int    m_printEveryMs;
    int    m_instK;

    double m_timeoutFactor;
    int    m_minTimeoutMs;
    int    m_maxTimeoutMs;

    double m_windowFactor; // moving window = windowFactor * timeoutMs (clamped)

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityStats> m_stats;
    quint64 m_badPackets = 0;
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
#include <QtGlobal>

// ---- Types (GLOBAL SCOPE) ----
struct EntityRates {
    double instHz = 0.0;     // 1 / mean(dt) over last K intervals
    double avgHz  = 0.0;     // (count-1) / totalDuration
    quint64 count = 0;

    bool   active = false;   // based on adaptive timeout
    qint64 staleMs = 0;      // how long since last packet
    qint64 timeoutMs = 0;    // adaptive timeout used for active 판단ı
};

using EntityRatesById = QHash<quint16, EntityRates>;

// Metatype macros: commas in template args are hidden via alias above.
Q_DECLARE_METATYPE(EntityRates)
Q_DECLARE_METATYPE(EntityRatesById)

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(int printEveryMs = 1000,
                             int instWindowIntervals = 5,   // K
                             double timeoutFactor = 3.0,    // timeout = factor * estPeriod
                             int minTimeoutMs = 200,
                             int maxTimeoutMs = 10000,
                             QObject* parent=nullptr)
        : QObject(parent),
          m_printEveryMs(printEveryMs),
          m_instK(qMax(1, instWindowIntervals)),
          m_timeoutFactor(timeoutFactor),
          m_minTimeoutMs(minTimeoutMs),
          m_maxTimeoutMs(maxTimeoutMs)
    {}

public slots:
    void start() {
        if (m_timer) return;

        // Thread'ler arası queued signal için güvenli kayıt:
        qRegisterMetaType<EntityRates>("EntityRates");
        qRegisterMetaType<EntityRatesById>("EntityRatesById");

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

        // First packet
        if (st.count == 0) {
            st.firstNs = nowNs;
            st.lastNs  = nowNs;
            st.lastArrivalNs = nowNs;
            st.count = 1;

            st.instHz = 0.0;
            st.avgHz  = 0.0;

            // period unknown yet -> use min timeout
            st.instPeriodMs = 0;
            st.avgPeriodMs  = 0;
            st.estPeriodMs  = 0;
            st.timeoutMs    = m_minTimeoutMs;
            return;
        }

        // inter-arrival
        const qint64 dtNs = nowNs - st.lastArrivalNs;
        st.lastArrivalNs = nowNs;

        if (dtNs > 0) {
            st.lastIntervalsNs.push_back(dtNs);
            if (st.lastIntervalsNs.size() > m_instK)
                st.lastIntervalsNs.remove(0); // pop_front
        }

        st.count++;
        st.lastNs = nowNs;

        // Rates
        st.instHz = computeInstHz(st.lastIntervalsNs);
        st.avgHz  = computeAvgHz(st.count, st.firstNs, st.lastNs);

        // Period estimates
        st.instPeriodMs = estimateInstPeriodMs(st.lastIntervalsNs);
        st.avgPeriodMs  = estimateAvgPeriodMs(st.count, st.firstNs, st.lastNs);

        // Combine (safe): choose the larger period => more tolerant timeout
        st.estPeriodMs = (st.instPeriodMs > 0 && st.avgPeriodMs > 0)
                         ? qMax(st.instPeriodMs, st.avgPeriodMs)
                         : (st.instPeriodMs > 0 ? st.instPeriodMs : st.avgPeriodMs);

        st.timeoutMs = computeAdaptiveTimeoutMs(st.estPeriodMs,
                                               m_timeoutFactor,
                                               m_minTimeoutMs,
                                               m_maxTimeoutMs);
    }

signals:
    void ratesUpdated(const EntityRatesById& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowNs = nowNanos();

        EntityRatesById out;
        out.reserve(m_stats.size());

        for (auto it = m_stats.begin(); it != m_stats.end(); ++it) {
            const quint16 id = it.key();
            const auto& st = it.value();

            EntityRates r;
            r.instHz = st.instHz;
            r.avgHz  = st.avgHz;
            r.count  = st.count;

            const qint64 ageNs = (st.count > 0) ? (nowNs - st.lastArrivalNs) : 0;
            const qint64 ageMs = (ageNs > 0) ? (ageNs / 1000000) : 0;

            r.staleMs = ageMs;

            const qint64 tmo = (st.timeoutMs > 0) ? st.timeoutMs : m_minTimeoutMs;
            r.timeoutMs = tmo;

            r.active = (st.count > 0) && (ageMs <= tmo);

            out.insert(id, r);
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

        QVector<qint64> lastIntervalsNs; // last K inter-arrival

        double instHz = 0.0;
        double avgHz  = 0.0;

        qint64 instPeriodMs = 0;
        qint64 avgPeriodMs  = 0;
        qint64 estPeriodMs  = 0;
        qint64 timeoutMs    = 0;
    };

    qint64 nowNanos() const {
        return m_clock.nsecsElapsed();
    }

    // ---- Rate helpers ----
    static double computeInstHz(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0.0;
        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;
        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0.0;
        return (double)(1.0e9L / meanNs);
    }

    static double computeAvgHz(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0.0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0.0;
        const long double durSec = (long double)durNs / 1.0e9L;
        return (double)((long double)(count - 1) / durSec);
    }

    // ---- Period helpers ----
    static qint64 estimateInstPeriodMs(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0;
        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;
        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0;
        return (qint64)(meanNs / 1.0e6L); // ns -> ms
    }

    static qint64 estimateAvgPeriodMs(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0;

        // avgPeriod = totalDuration / (count-1)
        const long double meanNs = (long double)durNs / (long double)(count - 1);
        return (qint64)(meanNs / 1.0e6L);
    }

    static qint64 computeAdaptiveTimeoutMs(qint64 periodMs,
                                          double factor,
                                          qint64 minTimeoutMs,
                                          qint64 maxTimeoutMs)
    {
        if (periodMs <= 0) return minTimeoutMs;

        long double t = (long double)periodMs * (long double)factor;
        qint64 timeout = (qint64)(t + 0.5L); // round

        if (timeout < minTimeoutMs) timeout = minTimeoutMs;
        if (timeout > maxTimeoutMs) timeout = maxTimeoutMs;
        return timeout;
    }

    // ✅ BURASI SENİN PROTOKOLÜNE GÖRE AYARLANACAK
    // Şimdilik: entityId, payload’ın ilk 2 byte’ı (big-endian)
    // Eğer entity id 17-18. byte (0-index offset 16) ise:
    //   if(payload.size() < 18) fail;
    //   id = qFromBigEndian<quint16>((uchar*)payload.constData() + 16);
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

    double m_timeoutFactor;
    int m_minTimeoutMs;
    int m_maxTimeoutMs;

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityStats> m_stats;
    quint64 m_badPackets = 0;
};

//
static void printRates(const EntityRatesById& byEntity, qint64 windowMs, quint64 badPkts) {
    qDebug().noquote() << "\n=== Rates (" << windowMs << "ms) bad=" << badPkts << "===";

    QList<quint16> keys = byEntity.keys();
    std::sort(keys.begin(), keys.end());

    qDebug().noquote() << "-- ACTIVE --";
    for (quint16 id : keys) {
        const auto r = byEntity.value(id);
        if (!r.active) continue;
        qDebug().noquote()
            << QString("Entity %1 | inst=%2 Hz | avg=%3 Hz | count=%4 | stale=%5ms | tmo=%6ms")
                   .arg(id)
                   .arg(r.instHz, 0, 'f', 2)
                   .arg(r.avgHz,  0, 'f', 2)
                   .arg(r.count)
                   .arg(r.staleMs)
                   .arg(r.timeoutMs);
    }

    qDebug().noquote() << "-- LAST (inactive) --";
    for (quint16 id : keys) {
        const auto r = byEntity.value(id);
        if (r.active) continue;
        qDebug().noquote()
            << QString("Entity %1 | last inst=%2 Hz | last avg=%3 Hz | count=%4 | last seen %5ms ago | tmo=%6ms")
                   .arg(id)
                   .arg(r.instHz, 0, 'f', 2)
                   .arg(r.avgHz,  0, 'f', 2)
                   .arg(r.count)
                   .arg(r.staleMs)
                   .arg(r.timeoutMs);
    }
}
//

#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QByteArray>
#include <QtEndian>
#include <QVector>
#include <QtGlobal>

// ✅ 1) Struct'ı GLOBAL SCOPE'a taşı
struct EntityRates {
    double instHz = 0.0;
    double avgHz  = 0.0;
    quint64 count = 0;
};

// ✅ 2) Q_DECLARE_METATYPE de GLOBAL SCOPE'da olsun
Q_DECLARE_METATYPE(EntityRates)
Q_DECLARE_METATYPE(QHash<quint16, EntityRates>)

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(int printEveryMs = 1000,
                             int instWindowIntervals = 5,
                             QObject* parent=nullptr)
        : QObject(parent),
          m_printEveryMs(printEveryMs),
          m_instK(qMax(1, instWindowIntervals)) {}

public slots:
    void start() {
        if (m_timer) return;

        // QueuedConnection ile thread arası yollayacaksan bu da iyi:
        qRegisterMetaType<QHash<quint16, EntityRates>>("QHash<quint16, EntityRates>");
        qRegisterMetaType<EntityRates>("EntityRates");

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

        const qint64 dtNs = nowNs - st.lastArrivalNs;
        st.lastArrivalNs = nowNs;

        if (dtNs > 0) {
            st.lastIntervalsNs.push_back(dtNs);
            if (st.lastIntervalsNs.size() > m_instK)
                st.lastIntervalsNs.remove(0);
        }

        st.count++;
        st.lastNs = nowNs;

        st.instHz = computeInstHz(st.lastIntervalsNs);
        st.avgHz  = computeAvgHz(st.count, st.firstNs, st.lastNs);
    }

signals:
    // ✅ 3) Sinyal artık EntityRates kullanıyor
    void ratesUpdated(const QHash<quint16, EntityRates>& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        QHash<quint16, EntityRates> out;
        out.reserve(m_stats.size());

        for (auto it = m_stats.begin(); it != m_stats.end(); ++it) {
            EntityRates r;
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
        QVector<qint64> lastIntervalsNs;
        double instHz = 0.0;
        double avgHz  = 0.0;
    };

    qint64 nowNanos() const { return m_clock.nsecsElapsed(); }

    static double computeInstHz(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0.0;
        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;
        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0.0;
        return (double)(1.0e9L / meanNs);
    }

    static double computeAvgHz(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0.0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0.0;
        const long double durSec = (long double)durNs / 1.0e9L;
        return (double)((long double)(count - 1) / durSec);
    }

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

// entity_rate_meter.h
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
        double instHz = 0.0;   // son K aralığın ortalamasından: 1/mean(dt)
        double avgHz  = 0.0;   // tüm ömür: (count-1) / (last-first)
        quint64 count = 0;     // toplam paket
    };
    Q_DECLARE_METATYPE(EntityRateMeter::Rates)

    explicit EntityRateMeter(int printEveryMs = 1000,
                             int instWindowIntervals = 5, // K: anlık için son kaç aralık?
                             QObject* parent=nullptr)
        : QObject(parent),
          m_printEveryMs(printEveryMs),
          m_instK(qMax(1, instWindowIntervals)) {}

public slots:
    void start() {
        if (m_timer) return;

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

        // ilk paket
        if (st.count == 0) {
            st.firstNs = nowNs;
            st.lastNs  = nowNs;
            st.lastArrivalNs = nowNs;
            st.count = 1;
            st.instHz = 0.0;
            st.avgHz  = 0.0;
            return;
        }

        // inter-arrival
        const qint64 dtNs = nowNs - st.lastArrivalNs;
        st.lastArrivalNs = nowNs;

        if (dtNs > 0) {
            st.lastIntervalsNs.push_back(dtNs);
            if (st.lastIntervalsNs.size() > m_instK)
                st.lastIntervalsNs.remove(0); // pop_front eşdeğeri
        }

        st.count++;
        st.lastNs = nowNs;

        st.instHz = computeInstHz(st.lastIntervalsNs);
        st.avgHz  = computeAvgHz(st.count, st.firstNs, st.lastNs);
    }

signals:
    void ratesUpdated(const QHash<quint16, Rates>& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);

private slots:
    void onTick() {
        QHash<quint16, Rates> out;
        out.reserve(m_stats.size());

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

        QVector<qint64> lastIntervalsNs; // son K inter-arrival
        double instHz = 0.0;
        double avgHz  = 0.0;
    };

    qint64 nowNanos() const {
        return m_clock.nsecsElapsed();
    }

    static double computeInstHz(const QVector<qint64>& intervalsNs) {
        if (intervalsNs.isEmpty()) return 0.0;

        long double sum = 0.0L;
        for (qint64 v : intervalsNs) sum += (long double)v;

        const long double meanNs = sum / (long double)intervalsNs.size();
        if (meanNs <= 0.0L) return 0.0;

        return (double)(1.0e9L / meanNs);
    }

    static double computeAvgHz(quint64 count, qint64 firstNs, qint64 lastNs) {
        if (count < 2) return 0.0;
        const qint64 durNs = lastNs - firstNs;
        if (durNs <= 0) return 0.0;

        const long double durSec = (long double)durNs / 1.0e9L;
        return (double)((long double)(count - 1) / durSec);
    }

    // ✅ BURASI SENİN PROTOKOLÜNE GÖRE AYARLANACAK
    // Şimdilik: entityId, payload’ın ilk 2 byte’ı (big-endian)
    // SENİN SENARYO (önceki mesajın): entity id 17-18. byte ise:
    //   if(payload.size() < 18) fail;
    //   id = qFromBigEndian<quint16>((uchar*)payload.constData() + 16);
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

// udp_worker_context.h
#pragma once
#include <QObject>
#include "udp_reader.h"
#include "entity_rate_meter.h"

class UdpWorkerContext : public QObject {
    Q_OBJECT
public:
    explicit UdpWorkerContext(quint16 port, int printEveryMs=1000, int instK=5, QObject* parent=nullptr)
        : QObject(parent), m_port(port)
    {
        m_reader = new UdpReader(this);
        m_meter  = new EntityRateMeter(printEveryMs, instK, this);

        // Reader thread -> Meter thread aynı contextteyse Direct de olur,
        // ama garanti olsun diye main tarafında Qt::QueuedConnection kullanmanı öneriyorum.
        connect(m_reader, &UdpReader::datagramReceived, m_meter, &EntityRateMeter::onDatagram);

        connect(m_meter,  &EntityRateMeter::ratesUpdated, this, &UdpWorkerContext::ratesUpdated);
        connect(m_reader, &UdpReader::errorOccurred,      this, &UdpWorkerContext::errorOccurred);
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
    void ratesUpdated(const QHash<quint16, EntityRateMeter::Rates>& byEntity,
                      qint64 printPeriodMs,
                      quint64 badPackets);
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
#include <algorithm>
#include "udp_worker_context.h"

static void printRates(const QHash<quint16, EntityRateMeter::Rates>& byEntity,
                       qint64 periodMs,
                       quint64 badPkts)
{
    qDebug().noquote() << "\n=== Rates (" << periodMs << "ms) bad=" << badPkts << "===";

    QList<quint16> keys = byEntity.keys();
    std::sort(keys.begin(), keys.end());

    for (quint16 id : keys) {
        const auto r = byEntity.value(id);
        qDebug().noquote()
            << QString("Entity %1 | inst=%2 Hz | avg=%3 Hz | count=%4")
                   .arg(id)
                   .arg(r.instHz, 0, 'f', 2)
                   .arg(r.avgHz,  0, 'f', 2)
                   .arg(r.count);
    }
}

int main(int argc, char *argv[]) {
    QCoreApplication a(argc, argv);

    const quint16 port = 5000;

    auto* th  = new QThread(&a);
    auto* ctx = new UdpWorkerContext(port, /*printEveryMs*/1000, /*instK*/5);
    ctx->moveToThread(th);

    QObject::connect(th, &QThread::started, ctx, &UdpWorkerContext::start, Qt::QueuedConnection);

    QObject::connect(ctx, &UdpWorkerContext::ratesUpdated,
                     [](const QHash<quint16, EntityRateMeter::Rates>& byEntity,
                        qint64 periodMs,
                        quint64 badPkts){
        printRates(byEntity, periodMs, badPkts);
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

