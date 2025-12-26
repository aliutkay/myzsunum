#pragma once

#include <string>
#include <cstddef>

#include <QtGlobal>

class QUdpSocket;
class QHostAddress;

namespace Example
{
   /// the value for a typical ethernet connection's maximum transfer unit.
   const unsigned int MTU_SIZE = 1500;

   /// UDP connection (Qt implementation)
   class Connection
   {
   public:
      void Connect(unsigned int port, const std::string& host, bool listen);
      void Disconnect();

      void Send(const char* buf, size_t numbytes);

      /// @param buf caller-allocated buffer (should be >= MTU_SIZE)
      /// @return the number of bytes read from the connection (0 if none)
      size_t Receive(char* buf);

   private:
      void HandleError(const char* where);

      QUdpSocket* mSocket = nullptr;
      // SDLNet_ResolveHost karşılığı
      // (host + port'u saklıyoruz; send'de hedef burası)
      QString     mHostStr;
      quint16     mPort = 0;
   };
}
