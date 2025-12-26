#include "Connection.h"
#include "Logging.h"

#include <QUdpSocket>
#include <QHostAddress>
#include <QString>
#include <sstream>
#include <cstring>

using namespace Example;

void Connection::Connect(unsigned int port, const std::string& host, bool listening)
{
   // SDL_Init/SDLNet_Init yerine: socket oluştur.
   Disconnect();

   mSocket = new QUdpSocket();
   mPort   = static_cast<quint16>(port);
   mHostStr = QString::fromStdString(host);

   // SDLNet_ResolveHost benzeri: host'u adrese çevir (IP ise direkt olur).
   // Hostname ise Qt, writeDatagram'da da çözebilir; biz burada kontrol ediyoruz.
   QHostAddress addr(mHostStr);
   if (addr.isNull()) {
      // Hostname olabilir (örn "localhost" veya DNS adı).
      // SDLNet_ResolveHost burada çözmeye çalışıyordu; Qt’de async DNS işleri var.
      // Çalışma mantığını bozmamak için: log’la ama yine de devam et (Qt gönderimde çözebilir).
      std::ostringstream strm;
      strm << "Can't parse address for: " << host << " (may be hostname).";
      LOG_ERROR(strm.str());
   }

   // SDLNet_UDP_Open(port) (listening) vs SDLNet_UDP_Open(0) (ephemeral)
   // Qt’de bind ile aynı mantık:
   if (listening) {
      const bool ok = mSocket->bind(QHostAddress::AnyIPv4, mPort,
                                   QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint);
      if (!ok) {
         HandleError("bind(listen)");
         Disconnect();
         return;
      }
   } else {
      // Ephemeral local port (0) - SDLNet_UDP_Open(0) benzeri
      const bool ok = mSocket->bind(QHostAddress::AnyIPv4, 0);
      if (!ok) {
         HandleError("bind(ephemeral)");
         Disconnect();
         return;
      }
   }
}

void Connection::Disconnect()
{
   if (mSocket) {
      mSocket->close();
      delete mSocket;
      mSocket = nullptr;
   }
}

void Connection::Send(const char* buf, size_t numbytes)
{
   if (numbytes < 1 || !mSocket) {
      return;
   }

   // SDLNet_AllocPacket + memcpy + SDLNet_UDP_Send karşılığı:
   // QUdpSocket direkt datagram gönderir.
   const qint64 written = mSocket->writeDatagram(
         buf,
         static_cast<qint64>(numbytes),
         QHostAddress(mHostStr),
         mPort);

   if (written <= 0) {
      HandleError("writeDatagram");
   }
}

size_t Connection::Receive(char* buf)
{
   if (!mSocket) return 0;

   // SDLNet_UDP_Recv 0 dönerse "paket yok" demekti.
   if (!mSocket->hasPendingDatagrams())
      return 0;

   qint64 pending = mSocket->pendingDatagramSize();
   if (pending <= 0)
      return 0;

   // SDL tarafında MTU_SIZE kadar packet buffer ayırıyordu.
   // Aynı mantık: en fazla MTU_SIZE kadar oku.
   qint64 toRead = pending;
   if (toRead > static_cast<qint64>(MTU_SIZE))
      toRead = static_cast<qint64>(MTU_SIZE);

   QHostAddress sender;
   quint16 senderPort = 0;

   const qint64 read = mSocket->readDatagram(buf, toRead, &sender, &senderPort);
   if (read < 0) {
      HandleError("readDatagram");
      return 0;
   }

   return static_cast<size_t>(read);
}

void Connection::HandleError(const char* where)
{
   std::ostringstream strm;
   strm << "A network error occurred at " << where;

   if (mSocket) {
      strm << ": " << mSocket->errorString().toStdString();
   }

   LOG_ERROR(strm.str());
}
