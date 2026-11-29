#include <openssl/ossl_typ.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl3.h>
#include <spdlog/logger.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "Forward.hpp"
#include "SSLConnection.hpp"
#include "Util.hpp"
#include "Common.hpp"
#include "Logger.hpp"

namespace eventhub {
namespace {

// Largest payload a single TLS record can carry.
constexpr std::size_t maxRecordPayload = 16 * 1024;

} // namespace

SSLConnection::SSLConnection(int fd, struct sockaddr_in* csin, Worker* worker, Config& cfg,
                             ConnectionCallbacks callbacks, SSL_CTX* ctx) :
  Connection(fd, csin, worker, cfg, std::move(callbacks)), _ssl(nullptr, SSL_free), _ssl_ctx(ctx) {
  _ssl_handshake_retries = 0;
  _init();
}

SSLConnection::~SSLConnection() {
}

void SSLConnection::_init() {
  _ssl = SSL_ptr(SSL_new(_ssl_ctx), SSL_free);
  if (_ssl == nullptr) {
    LOG->error("Failed to initialize SSL object for client {}", getIP());
    shutdown();
    return;
  }

  SSL_set_fd(_ssl.get(), _fd);
  SSL_set_accept_state(_ssl.get());

  // An interrupted SSL_write is retried from _write_buffer, which may have been
  // reallocated in the meantime. The bytes are the same, the address need not be.
  SSL_set_mode(_ssl.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
}

void SSLConnection::_handshake() {
  ERR_clear_error();
  int ret = SSL_accept(_ssl.get());

  if (_ssl_handshake_retries >= SSL_MAX_HANDSHAKE_RETRY) {
    LOG->error("Max SSL retries ({}) reached for client {}", _ssl_handshake_retries, getIP());
    shutdown();
    return;
  }

  if (ret <= 0) {
    int errorCode = SSL_get_error(_ssl.get(), ret);
    if (errorCode == SSL_ERROR_WANT_READ ||
        errorCode == SSL_ERROR_WANT_WRITE) {
      LOG->trace("OpenSSL retry handshake. Try #{}", _ssl_handshake_retries);
    } else {
      LOG->trace("Fatal error in SSL_accept: {} for client {}", Util::getSSLErrorString(errorCode), getIP());
      shutdown();
      return;
    }
  }

  _ssl_handshake_retries++;
}

/**
 * Write send buffer to the client.
 * Writes until the buffer is empty or the socket is full.
 * @return Number of bytes written, or the SSL_write result on a fatal error.
 **/
ssize_t SSLConnection::flushSendBuffer() {
  if (_write_buffer.empty() || isShutdown()) {
    _disableEpollOut();
    return 0;
  }

  std::size_t sent = 0;

  while (sent < _write_buffer.length()) {
    // A call that could not complete is repeated with the same bytes. The
    // buffer only grows at the end, so the size here never shrinks.
    const auto size = std::min(_write_buffer.length() - sent, maxRecordPayload);

    ERR_clear_error();
    const int ret = SSL_write(_ssl.get(), _write_buffer.data() + sent, static_cast<int>(size));

    if (ret > 0) {
      sent += ret;
      continue;
    }

    const int err = SSL_get_error(_ssl.get(), ret);

    if (!(err == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK)) &&
        err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_WANT_READ) {
      LOG->trace("write: SSL err: {} for client {}", Util::getSSLErrorString(err), getIP());
      shutdown();
      return ret;
    }

    break;
  }

  // Remove what was sent in one go, not record by record.
  if (sent > 0) {
    _pruneWriteBuffer(sent);
  }

  if (_write_buffer.empty()) {
    _disableEpollOut();
  } else {
    _enableEpollOut();
  }

  return sent;
}

void SSLConnection::read() {
  _read_buffer.clear();

  if (isShutdown()) {
    return;
  }

  if (!SSL_is_init_finished(_ssl.get())) {
    _handshake();
    return;
  }

  std::size_t bytesRead = 0;
  int ret          = 0;

  do {
    // If more read buffer capacity is required increase it by chunks of NET_READ_BUFFER_SIZE.
    if ((bytesRead + NET_READ_BUFFER_SIZE) > _read_buffer.capacity()) {
      std::size_t newCapacity = _read_buffer.capacity() + NET_READ_BUFFER_SIZE;

      if (newCapacity > MAX_DATA_FRAME_SIZE + NET_READ_BUFFER_SIZE) {
        LOG->error("Client {} exceeded max buffer size. Disconnecting.", getIP());
        shutdown();
        return;
      }

      // Retain data we have in the _read_buffer and copy it back after call to resize().
      // We have to do this since resize() invalidates existing data.
      std::vector<char> retain;
      retain.resize(bytesRead);
      memcpy(retain.data(), _read_buffer.data(), bytesRead);

      LOG->trace("Resizing readbuffer for client {} to {}", getIP(), newCapacity);
      _read_buffer.resize(newCapacity);
      memcpy(_read_buffer.data(), retain.data(), bytesRead);
    }

    ret = SSL_read(_ssl.get(), _read_buffer.data() + bytesRead, NET_READ_BUFFER_SIZE);

    if (ret > 0) {
      bytesRead += ret;
      continue;
    }

    int err = SSL_get_error(_ssl.get(), ret);
    if (err == SSL_ERROR_ZERO_RETURN) {
      // Client closed the connection.
      shutdown();
      return;
    } else if (err == SSL_ERROR_SYSCALL) {
      LOG->trace("OpenSSL read error: {} for client {}", Util::getSSLErrorString(ERR_get_error()), getIP());
      shutdown();
      return;
    }
  } while (ret > 0);

  _parseRequest(bytesRead);
}

} // namespace eventhub
