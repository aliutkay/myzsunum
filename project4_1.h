// entity_rate_meter.h  (FINAL v2 - drop by N)
// Key fixes:
// 1) Window assignment is now based on BOTH:
//    - requiredMs = need * periodEstMs  (need = minSamples)
//    - AND actual sample count in that window: N(window) >= need
//    => If a window has N < need, the entity "drops" from that window.
// 2) If it drops, we try larger windows (because they contain more samples).
//    If none satisfy N>=need (and w>requiredMs), it goes to "instant only" section.
// 3) Instant Hz rule kept:
//    - normally 1000/dt
//    - if stale > dt -> 1000/stale
// 4) Dropped section lines end with: "last signal Xms ago"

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
#include <climits>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(const QVector<int>& windowsMs,
                             int minSamples,
                             QObject* parent=nullptr)
        : QObject(parent),
          m_need(std::max(1, minSamples))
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
        m_timer->setInterval(m_minWindowMs); // refresh = smallest window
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

    void setWindows(const QVector<int>& windowsMs) {
        m_windowsMs = windowsMs;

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

    void setNeed(int minSamples) {
        m_need = std::max(1, minSamples);
    }

    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) { m_badPackets++; return; }

        const qint64 nowMs = nowMillis();
        auto& st = m_entities[entityId];

        if (st.hasLast) {
            st.lastIntervalMs = nowMs - st.lastArrivalMs;
            if (st.lastIntervalMs < 0) st.lastIntervalMs = 0;
        } else {
            st.hasLast = true;
        }
        st.lastArrivalMs = nowMs;

        st.arrivalsMs.push_back(nowMs);
        trimOld(st, nowMs);
    }

signals:
    void reportReady(const QString& reportText, quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowMs = nowMillis();

        QHash<int, QVector<QString>> linesByWindow;
        for (int w : m_windowsMs) linesByWindow.insert(w, {});
        QVector<QString> noWindowLines;

        QList<quint16> ids = m_entities.keys();
        std::sort(ids.begin(), ids.end());

        for (quint16 id : ids) {
            auto& st = m_entities[id];

            // --- stale & dt ---
            qint64 staleMs = -1;
            if (st.hasLast) {
                staleMs = nowMs - st.lastArrivalMs;
                if (staleMs < 0) staleMs = 0;
            }
            const qint64 dtMs = st.lastIntervalMs;

            // --- instant Hz (your rule) ---
            double instHz = 0.0;
            bool hasInstant = false;
            if (st.hasLast) {
                if (dtMs > 0 && staleMs >= 0) {
                    const qint64 denomMs = (staleMs > dtMs) ? staleMs : dtMs;
                    instHz = (denomMs > 0) ? (1000.0 / double(denomMs)) : 0.0;
                    hasInstant = true;
                } else if (staleMs > 0) {
                    instHz = 1000.0 / double(staleMs);
                    hasInstant = true;
                } else {
                    instHz = 0.0;
                    hasInstant = true;
                }
            }

            // --- instant period fallback ---
            qint64 instantPeriodMs = -1;
            if (dtMs > 0) instantPeriodMs = dtMs;
            else if (staleMs >= 0) instantPeriodMs = staleMs;

            // --- period estimate: if currently assigned and N>=2 => avg-based, else instant-based ---
            qint64 periodEstMs = -1;
            if (st.assignedWindowMs > 0) {
                const int wOld = st.assignedWindowMs;
                const int nOld = countWithinWindow(st, nowMs, wOld);
                if (nOld >= 2) {
                    periodEstMs = (qint64)((double(wOld) / double(nOld - 1)) + 0.5);
                }
            }
            if (periodEstMs <= 0) periodEstMs = instantPeriodMs;

            if (periodEstMs <= 0) {
                st.assignedWindowMs = 0;
                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period=NA | need=%3 | last signal %4ms ago")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg(m_need)
                        .arg((staleMs >= 0) ? staleMs : -1)
                );
                continue;
            }

            // requiredMs = need * periodEst
            const qint64 requiredMs = safeMulMs(periodEstMs, m_need);

            // --- choose window by BOTH constraints:
            //     (1) w > requiredMs
            //     (2) N(w) >= need
            const int chosen = pickWindowByRequiredAndCount(st, nowMs, requiredMs, m_need);

            if (chosen <= 0) {
                st.assignedWindowMs = 0;

                // period shown should revert to instant-based (so it won't "stick")
                const qint64 periodShowMs = (instantPeriodMs > 0) ? instantPeriodMs : periodEstMs;

                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period~%3ms | need=%4 (no avg window) | last signal %5ms ago")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg(periodShowMs > 0 ? periodShowMs : -1)
                        .arg(m_need)
                        .arg((staleMs >= 0) ? staleMs : -1)
                );
                continue;
            }

            // assigned window is valid NOW (guaranteed N>=need)
            st.assignedWindowMs = chosen;

            const int N = countWithinWindow(st, nowMs, chosen);
            const double avgHz = double(N) / (double(chosen) / 1000.0);

            // display period: prefer avg-based from chosen if N>=2 else instant fallback
            qint64 periodShowMs = (instantPeriodMs > 0) ? instantPeriodMs : periodEstMs;
            if (N >= 2) {
                periodShowMs = (qint64)((double(chosen) / double(N - 1)) + 0.5);
            }

            linesByWindow[chosen].push_back(
                QString("Entity %1 | inst=%2 Hz | avg(%3ms)=%4 Hz | N=%5/%6 | period~%7ms | stale=%8ms")
                    .arg(id)
                    .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                    .arg(chosen)
                    .arg(QString::number(avgHz, 'f', 3))
                    .arg(N)
                    .arg(m_need)
                    .arg(periodShowMs > 0 ? periodShowMs : -1)
                    .arg((staleMs >= 0) ? staleMs : -1)
            );
        }

        // --- output ---
        QString out;
        out += "\n================ RATE REPORT ================\n";
        out += QString("Refresh: %1 ms | need=%2\n").arg(m_minWindowMs).arg(m_need);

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

        int assignedWindowMs = 0;

        std::deque<qint64> arrivalsMs;
    };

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

    static qint64 safeMulMs(qint64 a, int b) {
        if (a <= 0 || b <= 0) return -1;
        const long double v = (long double)a * (long double)b;
        if (v > (long double)LLONG_MAX) return LLONG_MAX;
        return (qint64)(v + 0.5L);
    }

    // Pick the smallest window w that satisfies:
    //   (w > requiredMs) AND (N(w) >= need)
    int pickWindowByRequiredAndCount(const EntityState& st,
                                     qint64 nowMs,
                                     qint64 requiredMs,
                                     int need) const
    {
        if (requiredMs <= 0) return 0;

        for (int w : m_windowsMs) {
            if ((qint64)w <= requiredMs) continue; // must be strictly greater
            const int n = countWithinWindow(st, nowMs, w);
            if (n >= need) return w;
        }
        return 0;
    }

    // ✅ protocol unchanged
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

    int m_need = 1;

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityState> m_entities;
    quint64 m_badPackets = 0;
};

// entity_rate_meter.h  (FINAL)
// - Multi-window avg based on user windows (e.g. 100,1000,10000 ms)
// - Entity window assignment uses requiredMs = minSamples * periodEstMs
// - periodEstMs:
//    * if currently assigned & enough samples (N>=2): derived from avg in that window
//    * else: fallback to instant period (dt or stale)
// - Instant Hz rule (as you requested):
//    * normally from dt=lastIntervalMs
//    * if staleMs > dtMs -> use staleMs (decay) instead
// - If an entity "drops out" of any window, it is printed in "instant only" section,
//   and period is recomputed from instant fallback (NOT stuck).
// - Dropped entities line ends with: "last signal Xms ago"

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
#include <climits>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(const QVector<int>& windowsMs,
                             int minSamples,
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
        m_timer->setInterval(m_minWindowMs); // refresh = smallest window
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

    void setWindows(const QVector<int>& windowsMs) {
        m_windowsMs = windowsMs;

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

    // Connect UdpReader::datagramReceived here
    void onDatagram(const QByteArray& payload) {
        bool ok = false;
        const quint16 entityId = extractEntityId(payload, &ok);
        if (!ok) { m_badPackets++; return; }

        const qint64 nowMs = nowMillis();
        auto& st = m_entities[entityId];

        // dt = time between last two signals
        if (st.hasLast) {
            st.lastIntervalMs = nowMs - st.lastArrivalMs;
            if (st.lastIntervalMs < 0) st.lastIntervalMs = 0;
        } else {
            st.hasLast = true;
        }

        st.lastArrivalMs = nowMs;

        // timestamps for avg
        st.arrivalsMs.push_back(nowMs);
        trimOld(st, nowMs);
    }

signals:
    void reportReady(const QString& reportText, quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowMs = nowMillis();

        QHash<int, QVector<QString>> linesByWindow;
        for (int w : m_windowsMs) linesByWindow.insert(w, {});
        QVector<QString> noWindowLines;

        QList<quint16> ids = m_entities.keys();
        std::sort(ids.begin(), ids.end());

        for (quint16 id : ids) {
            auto& st = m_entities[id];

            // --- compute stale and dt ---
            qint64 staleMs = -1;
            if (st.hasLast) {
                staleMs = nowMs - st.lastArrivalMs;
                if (staleMs < 0) staleMs = 0;
            }
            const qint64 dtMs = st.lastIntervalMs;

            // Instant period fallback for window selection / display
            qint64 instantPeriodMs = -1;
            if (dtMs > 0) instantPeriodMs = dtMs;
            else if (staleMs >= 0) instantPeriodMs = staleMs;

            // Instant Hz (your rule): denom = dt, unless stale > dt -> denom = stale
            auto computeInstantHz = [&](double& outHz) -> bool {
                if (!st.hasLast) return false;

                if (dtMs > 0 && staleMs >= 0) {
                    const qint64 denomMs = (staleMs > dtMs) ? staleMs : dtMs;
                    outHz = (denomMs > 0) ? (1000.0 / double(denomMs)) : 0.0;
                    return true;
                }
                if (staleMs > 0) {
                    outHz = 1000.0 / double(staleMs);
                    return true;
                }
                outHz = 0.0;
                return true;
            };

            double instHz = 0.0;
            const bool hasInstant = computeInstantHz(instHz);

            // --- Period estimate (avg-based if assigned & enough samples; else instant fallback) ---
            qint64 periodEstMs = -1;

            // 1) If previously assigned, try avg-based period (ONLY if N>=2)
            if (st.assignedWindowMs > 0) {
                const int wOld = st.assignedWindowMs;
                const int nOld = countWithinWindow(st, nowMs, wOld);

                if (nOld >= 2) {
                    periodEstMs = (qint64)((double(wOld) / double(nOld - 1)) + 0.5);
                } else {
                    periodEstMs = -1; // not reliable
                }
            }

            // 2) If avg period not available, fall back to instant period
            if (periodEstMs <= 0) {
                periodEstMs = instantPeriodMs;
            }

            // Still unknown -> instant-only
            if (periodEstMs <= 0) {
                st.assignedWindowMs = 0;
                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period=NA | need=%3 | last signal %4ms ago")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg(m_minSamples)
                        .arg((staleMs >= 0) ? staleMs : -1)
                );
                continue;
            }

            // --- Decide window NOW ---
            const int newAssigned = pickWindowByMinSamples(periodEstMs, m_minSamples);

            // --- If it drops out of any window now -> instant-only, period from instant fallback ---
            if (newAssigned <= 0) {
                st.assignedWindowMs = 0;
                periodEstMs = instantPeriodMs;

                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period~%3ms | need=%4 (no avg window) | last signal %5ms ago")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg((periodEstMs > 0) ? periodEstMs : -1)
                        .arg(m_minSamples)
                        .arg((staleMs >= 0) ? staleMs : -1)
                );
                continue;
            }

            // --- Assigned -> update assignment ---
            st.assignedWindowMs = newAssigned;

            // For display: prefer avg-based period from NEW window if possible
            const int nNew = countWithinWindow(st, nowMs, newAssigned);
            if (nNew >= 2) {
                periodEstMs = (qint64)((double(newAssigned) / double(nNew - 1)) + 0.5);
            } else if (instantPeriodMs > 0) {
                periodEstMs = instantPeriodMs;
            }

            // Avg Hz: count in window / window_s
            const double avgHz = (double(nNew) / (double(newAssigned) / 1000.0));

            linesByWindow[newAssigned].push_back(
                QString("Entity %1 | inst=%2 Hz | avg(%3ms)=%4 Hz | N=%5 | periodEst~%6ms | stale=%7ms | need=%8")
                    .arg(id)
                    .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                    .arg(newAssigned)
                    .arg(QString::number(avgHz, 'f', 3))
                    .arg(nNew)
                    .arg(periodEstMs)
                    .arg((staleMs >= 0) ? staleMs : -1)
                    .arg(m_minSamples)
            );
        }

        // --- Output: smallest window on top ---
        QString out;
        out += "\n================ RATE REPORT ================\n";
        out += QString("Refresh: %1 ms | minSamples=%2\n").arg(m_minWindowMs).arg(m_minSamples);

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
        qint64 lastIntervalMs = -1; // dt

        int assignedWindowMs = 0;   // 0 => none

        std::deque<qint64> arrivalsMs;
    };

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

    int pickWindowByMinSamples(qint64 periodMs, int minSamples) const {
        if (periodMs <= 0) return 0;

        const long double requiredMsLd = (long double)periodMs * (long double)minSamples;
        const qint64 requiredMs = (requiredMsLd > (long double)LLONG_MAX) ? LLONG_MAX : (qint64)requiredMsLd;

        for (int w : m_windowsMs) {
            if ((qint64)w > requiredMs) return w; // strict >
        }
        return 0;
    }

    // ✅ Protocol: keep same as before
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

    int m_minSamples = 1;

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityState> m_entities;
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
#include <QString>
#include <algorithm>
#include <deque>
#include <climits>

class EntityRateMeter : public QObject {
    Q_OBJECT
public:
    explicit EntityRateMeter(const QVector<int>& windowsMs,
                             int minSamples,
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
        m_timer->setInterval(m_minWindowMs); // refresh = en küçük pencere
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

    void setWindows(const QVector<int>& windowsMs) {
        m_windowsMs = windowsMs;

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

        // son 2 sinyal arası (dt)
        if (st.hasLast) {
            st.lastIntervalMs = nowMs - st.lastArrivalMs;
            if (st.lastIntervalMs < 0) st.lastIntervalMs = 0;
        } else {
            st.hasLast = true;
        }

        st.lastArrivalMs = nowMs;

        // avg için timestamp
        st.arrivalsMs.push_back(nowMs);
        trimOld(st, nowMs);
    }

signals:
    void reportReady(const QString& reportText, quint64 badPackets);

private slots:
    void onTick() {
        const qint64 nowMs = nowMillis();

        QHash<int, QVector<QString>> linesByWindow;
        for (int w : m_windowsMs) linesByWindow.insert(w, {});
        QVector<QString> noWindowLines;

        QList<quint16> ids = m_entities.keys();
        std::sort(ids.begin(), ids.end());

        for (quint16 id : ids) {
            auto& st = m_entities[id];

            // -------------------------
            // Instant Hz (senin istediğin kural):
            // - Normal: 1000/dt (dt=son 2 sinyal arası)
            // - Eğer stale > dt: 1000/stale (decay)
            // -------------------------
            double instHz = 0.0;
            bool hasInstant = false;

            qint64 staleMs = -1;
            if (st.hasLast) {
                staleMs = nowMs - st.lastArrivalMs;
                if (staleMs < 0) staleMs = 0;

                const qint64 dtMs = st.lastIntervalMs; // dt (son 2 sinyal arası)

                if (dtMs > 0) {
                    const qint64 denomMs = (staleMs > dtMs) ? staleMs : dtMs;
                    instHz = (denomMs > 0) ? (1000.0 / double(denomMs)) : 0.0;
                    hasInstant = true;
                } else {
                    // dt bilinmiyorsa (ilk paket vs.) -> stale ile
                    instHz = (staleMs > 0) ? (1000.0 / double(staleMs)) : 0.0;
                    hasInstant = true;
                }
            }

            // -------------------------
            // Periyot tahmini (window seçimi için)
            // - pencereye girdiyse: avg üzerinden
            // - girmediyse: lastInterval (varsa) yoksa stale
            // -------------------------
            qint64 periodEstMs = -1;

            if (st.assignedWindowMs > 0) {
                const int w = st.assignedWindowMs;
                const int n = countWithinWindow(st, nowMs, w);

                if (n >= 2) {
                    periodEstMs = (qint64)( (double(w) / double(n - 1)) + 0.5 );
                } else if (n == 1) {
                    periodEstMs = w; // konservatif
                } else {
                    periodEstMs = (st.lastIntervalMs > 0) ? st.lastIntervalMs : staleMs;
                }
            } else {
                if (st.lastIntervalMs > 0) periodEstMs = st.lastIntervalMs;
                else periodEstMs = staleMs;
            }

            // period kötü ise
            if (periodEstMs <= 0) {
                st.assignedWindowMs = 0;
                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period=NA | need=%3")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg(m_minSamples)
                );
                continue;
            }

            // -------------------------
            // Window seçimi: required = minSamples * periodEst
            // -------------------------
            const int newAssigned = pickWindowByMinSamples(periodEstMs, m_minSamples);
            st.assignedWindowMs = newAssigned;

            if (newAssigned <= 0) {
                noWindowLines.push_back(
                    QString("Entity %1 | inst=%2 Hz | period~%3ms | need=%4 (no avg window)")
                        .arg(id)
                        .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                        .arg(periodEstMs)
                        .arg(m_minSamples)
                );
                continue;
            }

            // -------------------------
            // Average Hz: pencere içinde kaç paket / pencere_s
            // -------------------------
            const int countInWin = countWithinWindow(st, nowMs, newAssigned);
            const double avgHz = (double(countInWin) / (double(newAssigned) / 1000.0));

            linesByWindow[newAssigned].push_back(
                QString("Entity %1 | inst=%2 Hz | avg(%3ms)=%4 Hz | N=%5 | periodEst~%6ms | stale=%7ms | need=%8")
                    .arg(id)
                    .arg(hasInstant ? QString::number(instHz, 'f', 3) : "NA")
                    .arg(newAssigned)
                    .arg(QString::number(avgHz, 'f', 3))
                    .arg(countInWin)
                    .arg(periodEstMs)
                    .arg(staleMs)
                    .arg(m_minSamples)
            );
        }

        // -------------------------
        // Output: küçük pencere en üstte
        // -------------------------
        QString out;
        out += "\n================ RATE REPORT ================\n";
        out += QString("Refresh: %1 ms | minSamples=%2\n").arg(m_minWindowMs).arg(m_minSamples);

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
        qint64 lastIntervalMs = -1;  // dt

        int assignedWindowMs = 0;    // pencereye girdiyse burada kalır

        std::deque<qint64> arrivalsMs;
    };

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

    int pickWindowByMinSamples(qint64 periodMs, int minSamples) const {
        if (periodMs <= 0) return 0;

        const long double requiredMsLd = (long double)periodMs * (long double)minSamples;
        const qint64 requiredMs = (requiredMsLd > (long double)LLONG_MAX) ? LLONG_MAX : (qint64)requiredMsLd;

        for (int w : m_windowsMs) {
            if ((qint64)w > requiredMs) return w; // strict >
        }
        return 0;
    }

    // ✅ protocol: DEĞİŞTİRMEDİM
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

    int m_minSamples = 1;

    QTimer* m_timer = nullptr;
    QElapsedTimer m_clock;

    QHash<quint16, EntityState> m_entities;
    quint64 m_badPackets = 0;
};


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
                              int printEveryMs,
                              QObject* parent=nullptr)
        : QObject(parent),
          m_port(port),
          m_printEveryMs(printEveryMs)
    {
        m_reader = new UdpReader(this);
        m_meter  = new EntityRateMeter(windowsMs, minSamples, this);

        connect(m_reader, &UdpReader::datagramReceived,
                m_meter,  &EntityRateMeter::onDatagram,
                Qt::DirectConnection);

        connect(m_meter,  &EntityRateMeter::reportReady,
                this,     &UdpWorkerContext::onReportReady,
                Qt::DirectConnection);

        connect(m_reader, &UdpReader::errorOccurred,
                this,     &UdpWorkerContext::errorOccurred,
                Qt::DirectConnection);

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
        m_hasReport = false;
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



#include <QCoreApplication>
#include <QThread>
#include <QDebug>
#include <QMetaObject>
#include <QString>
#include <algorithm>

#include "udp_worker_context.h"

struct Defaults {
    static constexpr quint16 PORT = 5000;
    static constexpr int MIN_SAMPLES = 5;
    static constexpr int PRINT_EVERY_MS = 1000;
    static QVector<int> WINDOWS() { return {100, 1000, 10000}; }
};

// Kullanım:
//   app.exe <minSamples> <printEveryMs> <w1> <w2> ...
static void parseArgs(int argc, char* argv[],
                      int& minSamples,
                      int& printEveryMs,
                      QVector<int>& windows)
{
    minSamples = Defaults::MIN_SAMPLES;
    printEveryMs = Defaults::PRINT_EVERY_MS;
    windows = Defaults::WINDOWS();

    if (argc >= 4) {
        bool ok1=false, ok2=false;
        const int ms = QString::fromLocal8Bit(argv[1]).toInt(&ok1);
        const int pe = QString::fromLocal8Bit(argv[2]).toInt(&ok2);

        if (ok1 && ms > 0) minSamples = ms;
        if (ok2 && pe > 0) printEveryMs = pe;

        QVector<int> w;
        for (int i = 3; i < argc; ++i) {
            bool ok=false;
            const int val = QString::fromLocal8Bit(argv[i]).toInt(&ok);
            if (ok && val > 0) w.push_back(val);
        }
        if (!w.isEmpty()) windows = w;
    }

    std::sort(windows.begin(), windows.end());
    windows.erase(std::unique(windows.begin(), windows.end()), windows.end());
}

static QString joinInts(const QVector<int>& v) {
    QString s;
    for (int i=0;i<v.size();++i) { if(i) s += ","; s += QString::number(v[i]); }
    return s;
}

int main(int argc, char *argv[]) {
    QCoreApplication a(argc, argv);

    int minSamples, printEveryMs;
    QVector<int> windows;
    parseArgs(argc, argv, minSamples, printEveryMs, windows);

    qDebug().noquote()
        << "Starting UDP rate monitor on port" << Defaults::PORT
        << "| minSamples=" << minSamples
        << "| printEveryMs=" << printEveryMs
        << "| windowsMs=" << joinInts(windows);

    auto* th  = new QThread(&a);
    auto* ctx = new UdpWorkerContext(Defaults::PORT, windows, minSamples, printEveryMs);
    ctx->moveToThread(th);

    QObject::connect(th, &QThread::started, ctx, &UdpWorkerContext::start, Qt::QueuedConnection);

    QObject::connect(ctx, &UdpWorkerContext::reportReady,
                     [](const QString& reportText, quint64){
        qDebug().noquote() << reportText;
    });

    QObject::connect(ctx, &UdpWorkerContext::errorOccurred,
                     [](const QString& msg){
        qWarning().noquote() << msg;
    });

    QObject::connect(th, &QThread::finished, ctx, &QObject::deleteLater);

    QObject::connect(&a, &QCoreApplication::aboutToQuit, [&](){
        QMetaObject::invokeMethod(ctx, "stop", Qt::BlockingQueuedConnection);
        th->quit();
        th->wait();
    });

    th->start();
    return a.exec();
}
