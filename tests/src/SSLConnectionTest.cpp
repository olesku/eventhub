#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <unistd.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "Config.hpp"
#include "ConnectionWorker.hpp"
#include "SSLConnection.hpp"
#include "Server.hpp"

namespace eventhub {
namespace {

using Type    = ConfigValueType;
using Setting = ConfigValueSettings;

const ConfigMap sslConfig = {
    {"redis_host", Type::STRING, "localhost", Setting::REQUIRED},
    {"redis_port", Type::INT, "6379", Setting::REQUIRED},
    {"redis_pool_size", Type::INT, "1", Setting::REQUIRED},
    {"redis_password", Type::STRING, "", Setting::OPTIONAL},
    {"redis_prefix", Type::STRING, "eventhub_test", Setting::OPTIONAL},
    {"disable_auth", Type::BOOL, "true", Setting::REQUIRED},
    {"jwt_secret", Type::STRING, "test", Setting::REQUIRED},
    {"enable_cache", Type::BOOL, "false", Setting::REQUIRED},
};

using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SslPtr    = std::unique_ptr<SSL, decltype(&SSL_free)>;

// A server context with a throwaway self signed certificate.
SslCtxPtr serverContext() {
  SslCtxPtr ctx(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
  std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);

  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
  X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
  X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
  X509_set_pubkey(cert.get(), key.get());

  std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
  X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
  X509_set_subject_name(cert.get(), name.get());
  X509_set_issuer_name(cert.get(), name.get());

  REQUIRE(X509_sign(cert.get(), key.get(), EVP_sha256()) > 0);
  REQUIRE(SSL_CTX_use_certificate(ctx.get(), cert.get()) == 1);
  REQUIRE(SSL_CTX_use_PrivateKey(ctx.get(), key.get()) == 1);

  return ctx;
}

// An SSLConnection and the client talking to it, joined by a socket pair.
struct TlsPair {
  Config cfg{sslConfig};
  std::unique_ptr<Server> server;
  std::unique_ptr<Worker> worker;
  SslCtxPtr serverCtx{serverContext()};
  SslCtxPtr clientCtx{SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
  SslPtr client{nullptr, SSL_free};
  std::shared_ptr<SSLConnection> conn;
  int clientFd = -1;

  explicit TlsPair(ConnectionCallbacks callbacks = {}) {
    cfg.load();
    server = std::make_unique<Server>(cfg);
    worker = std::make_unique<Worker>(server.get(), 1);

    int fds[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    clientFd = fds[1];

    sockaddr_in address{};
    conn = std::make_shared<SSLConnection>(fds[0], &address, worker.get(), cfg, std::move(callbacks), serverCtx.get());
    client.reset(SSL_new(clientCtx.get()));
    SSL_set_fd(client.get(), clientFd);
    SSL_set_connect_state(client.get());

    for (int i = 0; i < 4 && !SSL_is_init_finished(client.get()); ++i) {
      SSL_do_handshake(client.get());
      conn->read();
    }
    conn->read(); // The client's Finished message.
    REQUIRE(SSL_is_init_finished(client.get()));
  }

  ~TlsPair() {
    conn.reset();
    close(clientFd);
  }

  // Append everything that can be read without the server sending more.
  void receive(std::string& output) {
    char buffer[16384];
    int ret;
    while ((ret = SSL_read(client.get(), buffer, sizeof(buffer))) > 0) {
      output.append(buffer, ret);
    }
  }
};

std::string pattern(std::size_t size, char seed) {
  std::string data(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    data[i] = static_cast<char>(seed + i % 251);
  }
  return data;
}

// A masked binary frame as a client would send it. The all zero mask key leaves
// the payload as it is.
std::string clientFrame(const std::string& payload) {
  REQUIRE(payload.size() > 125);
  REQUIRE(payload.size() <= 65535);

  std::string frame{'\x82', '\xfe', static_cast<char>(payload.size() >> 8), static_cast<char>(payload.size())};
  frame.append(4, '\0');
  return frame + payload;
}

} // namespace

TEST_CASE("A TLS read handles one record at a time", "[ssl]") {
  std::vector<std::string> messages;
  ConnectionCallbacks callbacks;
  callbacks.onWebSocketMessage = [&messages](Connection&, websocket::FrameType, const std::string& data) {
    messages.push_back(data);
  };
  TlsPair pair(std::move(callbacks));
  pair.conn->setState(ConnectionState::WEBSOCKET);

  // Two records, each holding several frames that are larger than the read buffer.
  std::vector<std::string> sent;
  for (const char seed : {'a', 'q'}) {
    std::string record;
    for (int i = 0; i < 4; ++i) {
      sent.push_back(pattern(2000, static_cast<char>(seed + i)));
      record += clientFrame(sent.back());
    }
    REQUIRE(SSL_write(pair.client.get(), record.data(), static_cast<int>(record.size())) == static_cast<int>(record.size()));
  }

  pair.conn->read();
  CHECK(messages.size() == 4);

  pair.conn->read();
  CHECK(messages == sent);
  CHECK_FALSE(pair.conn->isShutdown());
}

TEST_CASE("A TLS write sends everything the socket has room for at once", "[ssl]") {
  TlsPair pair;
  const auto message = pattern(64 * 1024, 'a');

  pair.conn->write(message);

  // No further flush: one write() has to have handed it all to the socket.
  std::string received;
  pair.receive(received);
  CHECK(received.size() == message.size());
  CHECK(received == message);
}

TEST_CASE("A TLS write interrupted by a full socket resumes after more data is queued", "[ssl]") {
  TlsPair pair;
  // Far larger than the socket buffer, so the first write cannot complete.
  const auto first  = pattern(1024 * 1024, 'a');
  // Appending this moves the write buffer while a record is pending.
  const auto second = pattern(2 * 1024 * 1024, 'q');

  pair.conn->write(first);
  pair.conn->write(second);
  REQUIRE_FALSE(pair.conn->isShutdown());

  std::string received;
  const auto expected = first.size() + second.size();
  for (int i = 0; i < 100000 && received.size() < expected && !pair.conn->isShutdown(); ++i) {
    pair.receive(received);
    pair.conn->flushSendBuffer();
  }

  CHECK_FALSE(pair.conn->isShutdown());
  CHECK(received.size() == expected);
  CHECK(received == first + second);
}

TEST_CASE("A TLS connection closes once a shutdown-after-flush has been sent", "[ssl]") {
  TlsPair pair;
  // Larger than the socket buffer, so it cannot all be sent at once.
  const auto message = pattern(1024 * 1024, 'a');

  pair.conn->write(message);
  pair.conn->shutdownAfterFlush();
  REQUIRE_FALSE(pair.conn->isShutdown());

  std::string received;
  for (int i = 0; i < 100000 && received.size() < message.size() && !pair.conn->isShutdown(); ++i) {
    pair.receive(received);
    pair.conn->flushSendBuffer();
  }
  pair.receive(received); // What was still in the socket when it closed.

  CHECK(received == message);
  CHECK(pair.conn->isShutdown());
}

} // namespace eventhub
