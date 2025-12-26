#include "Connection.h"                  // Qt-ported: QUdpSocket based
#include "EntityStatePduProcessor.h"
#include "Utils.h"

#include <dis6/utils/IncomingMessage.h>
#include <dis6/EntityStatePdu.h>

#include <cstddef>
#include <cstring>
#include <iostream>

#include <QCoreApplication>
#include <QThread>

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);

    unsigned int port(62040);
    std::string ip("224.0.0.1");
    if (argc > 2)
    {
        port = Example::ToType<unsigned int>(argv[1]);
        ip = argv[2];
    }

    Example::Connection multicast;
    multicast.Connect(port, ip, true);

    DIS::Endian endian = DIS::BIG;

    char buffer[Example::MTU_SIZE + 1];
    buffer[Example::MTU_SIZE] = '\0';

    Example::EntityStatePduProcessor processor;

    const unsigned char es_pdu_type = 1;
    DIS::IncomingMessage incoming;
    incoming.AddProcessor(es_pdu_type, &processor);

    while (true)
    {
        // QUdpSocket tarafında da (bizim Connection::Receive implementasyonumuzda)
        // veri yoksa 0 dönecek şekilde non-blocking mantık korunuyor.
        size_t bytes_read = multicast.Receive(buffer);

        // bytes_read 0 ise Process genelde no-op olmalı, ama emin olmak için koruyalım:
        if (bytes_read > 0)
        {
            incoming.Process(buffer, bytes_read, endian);
        }

        // SDL'deki Example::sleep(10) karşılığı:
        // non-blocking polling loop CPU'yu yakmasın diye küçük gecikme
        QThread::msleep(10);
    }

    // (Bu kısım pratikte unreachable, ama mantık aynı şekilde bırakıldı)
    incoming.RemoveProcessor(es_pdu_type, &processor);
    multicast.Disconnect();
    return 0;
}
