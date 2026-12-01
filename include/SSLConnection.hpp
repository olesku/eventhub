#pragma once

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/ossl_typ.h>
#include <sys/types.h>
#include <memory>

#include "Forward.hpp"
#include "Connection.hpp"

namespace eventhub {

class SSLConnection final : public Connection {
public:
  SSLConnection(int fd, struct sockaddr_in* csin, Worker* worker, Config& cfg,
                ConnectionCallbacks callbacks, SSL_CTX* ctx);
  ~SSLConnection();

  void read() override;

private:
  using SSL_ptr = std::unique_ptr<SSL, decltype(&SSL_free)>;

  SSL_ptr _ssl;
  SSL_CTX* _ssl_ctx;
  unsigned int _ssl_handshake_retries;

  ssize_t _transmit(const char* data, std::size_t size) override;
  ssize_t _send() override;
  void _init();
  void _handshake();
};

} // namespace eventhub
