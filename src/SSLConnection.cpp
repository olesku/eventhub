#include <openssl/ossl_typ.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl3.h>
#include <spdlog/logger.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>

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

  // An interrupted SSL_write is retried with the same bytes gathered again, so
  // the address need not be the same.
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

ssize_t SSLConnection::_transmit(const char* data, std::size_t size) {
  ERR_clear_error();
  const int ret = SSL_write(_ssl.get(), data, static_cast<int>(size));

  if (ret > 0) {
    return ret;
  }

  const int err = SSL_get_error(_ssl.get(), ret);

  if ((err == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK)) ||
      err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
    return 0;
  }

  LOG->trace("write: SSL err: {} for client {}", Util::getSSLErrorString(err), getIP());
  shutdown();
  return -1;
}

/**
 * Send queued data until the queue is empty or the socket is full.
 * @return Number of bytes written, or a negative value after an error.
 **/
ssize_t SSLConnection::_send() {
  // OpenSSL has no writev(). Writing each area by itself would give every frame
  // header a record of its own, so they are gathered into full records here.
  thread_local std::array<char, maxRecordPayload> record;
  struct iovec iov[64];
  ssize_t sent = 0;

  while (!_write_queue.empty()) {
    const auto count = _write_queue.fill(iov, std::size(iov));
    std::size_t size = 0;

    for (std::size_t i = 0; i < count && size < record.size(); ++i) {
      const auto length = std::min(iov[i].iov_len, record.size() - size);
      std::memcpy(record.data() + size, iov[i].iov_base, length);
      size += length;
    }

    // A call that could not complete must be repeated with the same bytes, and
    // at least as many. Nothing is consumed until it succeeds, and the queue
    // only grows at the end, so gathering again gives just that.
    const ssize_t ret = _transmit(record.data(), size);

    if (ret <= 0) {
      return ret < 0 ? ret : sent;
    }

    _write_queue.consume(ret);
    sent += ret;
  }

  return sent;
}

/**
 * Read one TLS record from the client and parse it.
 * Each piece is parsed as soon as it is decrypted, so the read buffer never
 * grows and the message size limit is left to the parsers.
 */
void SSLConnection::read() {
  if (isShutdown()) {
    return;
  }

  if (!SSL_is_init_finished(_ssl.get())) {
    _handshake();
    return;
  }

  // SSL_read decrypts a whole record, which can be larger than our buffer.
  // epoll only knows about the socket, so what OpenSSL still holds has to be
  // read now. Anything left in the socket causes a new event, which lets other
  // connections on this worker have their turn first.
  do {
    ERR_clear_error();
    const int ret = SSL_read(_ssl.get(), _read_buffer.data(), static_cast<int>(_read_buffer.size()));

    if (ret <= 0) {
      const int err = SSL_get_error(_ssl.get(), ret);

      // WANT_READ and WANT_WRITE only mean that we have to wait.
      if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
        LOG->trace("read: SSL err: {} for client {}", Util::getSSLErrorString(err), getIP());
        shutdown();
      }
      return;
    }

    _parseRequest(ret);
  } while (!isShutdown() && SSL_pending(_ssl.get()) > 0);
}

} // namespace eventhub
