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
        if (!m_sock->bind(QHostAddress::AnyIPv4, port)) {
            emit errorOccurred(QString("Bind failed: %1").arg(m_sock->errorString()));
            return;
        }

        connect(m_sock, &QUdpSocket::readyRead, this, &UdpReader::onReadyRead);
        emit started(port);
    }

    void stop() {
        if (!m_sock) return;
        m_sock->close();
        m_sock->deleteLater();
        m_sock = nullptr;
        emit stopped();
    }

signals:
    void datagramReceived(const QByteArray& payload);   // istersen addr/port da eklenir
    void packetReceived();                               // frekans için “ping” sinyali
    void started(quint16 port);
    void stopped();
    void errorOccurred(const QString& msg);

private slots:
    void onReadyRead() {
        while (m_sock && m_sock->hasPendingDatagrams()) {
            QNetworkDatagram dg = m_sock->receiveDatagram();
            emit datagramReceived(dg.data());
            emit packetReceived();
        }
    }

private:
    QUdpSocket* m_sock = nullptr;
};

// rate_meter.h
#pragma once
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>

class RateMeter : public QObject {
    Q_OBJECT
public:
    explicit RateMeter(int windowMs = 1000, QObject* parent=nullptr)
        : QObject(parent), m_windowMs(windowMs) {}

public slots:
    void start() {
        if (m_timer) return;

        m_timer = new QTimer(this);
        m_timer->setInterval(m_windowMs);
        connect(m_timer, &QTimer::timeout, this, &RateMeter::onTick);

        m_elapsed.start();
        m_timer->start();
        emit started(m_windowMs);
    }

    void stop() {
        if (!m_timer) return;
        m_timer->stop();
        m_timer->deleteLater();
        m_timer = nullptr;
        emit stopped();
    }

    void onPacket() {  // UdpReader’dan bağlanacak
        m_packetCount++;
    }

signals:
    void rateUpdated(double hz, double emaHz, quint64 packetsInWindow, qint64 windowMs);
    void started(int windowMs);
    void stopped();

private slots:
    void onTick() {
        const qint64 ms = m_elapsed.restart();
        if (ms <= 0) return;

        const double seconds = ms / 1000.0;
        const double hz = m_packetCount / seconds;

        const double alpha = 0.2;
        if (!m_emaInit) { m_emaHz = hz; m_emaInit = true; }
        else            { m_emaHz = alpha * hz + (1.0 - alpha) * m_emaHz; }

        emit rateUpdated(hz, m_emaHz, m_packetCount, ms);
        m_packetCount = 0;
    }

private:
    int m_windowMs;
    QTimer* m_timer = nullptr;
    QElapsedTimer m_elapsed;

    quint64 m_packetCount = 0;
    double m_emaHz = 0.0;
    bool m_emaInit = false;
};

// udp_worker_context.h
#pragma once
#include <QObject>
#include "udp_reader.h"
#include "rate_meter.h"

class UdpWorkerContext : public QObject {
    Q_OBJECT
public:
    explicit UdpWorkerContext(quint16 port, int windowMs=1000, QObject* parent=nullptr)
        : QObject(parent), m_port(port), m_windowMs(windowMs)
    {
        m_reader = new UdpReader(this);
        m_meter  = new RateMeter(windowMs, this);

        // Reader -> Meter
        connect(m_reader, &UdpReader::packetReceived, m_meter, &RateMeter::onPacket);

        // Meter output’u dışarı aktar
        connect(m_meter, &RateMeter::rateUpdated, this, &UdpWorkerContext::rateUpdated);

        // Reader datalarını da dışarı istersen
        connect(m_reader, &UdpReader::datagramReceived, this, &UdpWorkerContext::datagramReceived);
        connect(m_reader, &UdpReader::errorOccurred, this, &UdpWorkerContext::errorOccurred);
    }

public slots:
    void start() {
        m_meter->start();
        m_reader->start(m_port);
        emit started();
    }

    void stop() {
        m_reader->stop();
        m_meter->stop();
        emit stopped();
    }

signals:
    void rateUpdated(double hz, double emaHz, quint64 packetsInWindow, qint64 windowMs);
    void datagramReceived(const QByteArray& payload);
    void errorOccurred(const QString& msg);
    void started();
    void stopped();

private:
    quint16 m_port;
    int m_windowMs;
    UdpReader* m_reader = nullptr;
    RateMeter* m_meter = nullptr;
};


#include <QCoreApplication>
#include <QThread>
#include <QDebug>
#include "udp_worker_context.h"

int main(int argc, char *argv[]) {
    QCoreApplication a(argc, argv);

    const quint16 port = 5000;

    QThread* th = new QThread(&a);
    auto* ctx = new UdpWorkerContext(port, 1000);

    ctx->moveToThread(th);

    QObject::connect(th, &QThread::started, ctx, &UdpWorkerContext::start);
    QObject::connect(&a, &QCoreApplication::aboutToQuit, ctx, &UdpWorkerContext::stop);

    QObject::connect(ctx, &UdpWorkerContext::rateUpdated,
                     [](double hz, double ema, quint64 pkts, qint64 ms){
        qDebug() << "Rate:" << hz << "pkts/s | EMA:" << ema
                 << "| pkts:" << pkts << "| win(ms):" << ms;
    });

    QObject::connect(ctx, &UdpWorkerContext::errorOccurred,
                     [](const QString& e){ qWarning() << e; });

    // Temiz kapanış
    QObject::connect(th, &QThread::finished, ctx, &QObject::deleteLater);
    QObject::connect(&a, &QCoreApplication::aboutToQuit, th, &QThread::quit);
    QObject::connect(&a, &QCoreApplication::aboutToQuit, th, &QThread::wait);

    th->start();
    return a.exec();
}
