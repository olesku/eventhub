<p>
  <img alt="Eventhub" width="310" src="./docs/images/logo.svg" />
</p>

![Build Status](https://github.com/olesku/eventhub/actions/workflows/build.yaml/badge.svg?branch=master)
[![Container image on GHCR](https://img.shields.io/badge/ghcr.io-olesku%2Feventhub-blue?logo=github)](https://github.com/olesku/eventhub/pkgs/container/eventhub)

Eventhub is a high-performance pub/sub server over WebSocket, written in modern C++.
It implements the [publish-subscribe pattern](https://en.wikipedia.org/wiki/Publish%E2%80%93subscribe_pattern) and organizes messages around **topics**.

The key focus of the project is to deliver high performance and ease of integration.

<p align="center">
  <a href="./docs/images/grafana_dashboard.png">
    <img alt="Eventhub Grafana dashboard" src="./docs/images/grafana_dashboard_thumb.png" />
  </a>
</p>

## Concepts

### Topics

A topic is a named feed to which clients publish and subscribe. A topic can have any number of publishers and subscribers, and every message published on a topic receives a distinct ID before it is distributed to all clients subscribed to that topic or to a matching [topic pattern](#topic-patterns).

Topics are path-based and may contain `a-z`, `A-Z`, `0-9`, and `/`.

**Examples:**
* `myTopic`
* `myTopic/foo/bar`

### Topic patterns

A client can subscribe to any number of topics, topic patterns, or both.
A pattern works like a regular expression that matches several topics with a single subscription.

*Note: Patterns are only used for subscriptions. You always publish to a distinct topic.*

Eventhub uses the same pattern layout as MQTT, where `+` matches a single level and `#` matches multiple levels.

**Examples:**
* `myTopic/+/bar` matches `myTopic/<anything>/bar`
* `myTopic/#` matches `myTopic/<anything>`

### Eventlog

All published messages are stored in an event log that clients can query to retrieve messages from a given time frame. For example, when a client reconnects after being disconnected, it can request the log to catch up on all events published since its last received message.

### Authentication

When authentication is enabled, every client must authenticate with an HS256 JWT token. The token defines which topics a client may publish to and subscribe from, and must be signed with the `jwt_secret` configured on your Eventhub instance so the server can verify it.

The authentication token is sent to Eventhub either through the `Authorization` header or the `auth` HTTP query parameter.

**Example token:**
```json
{
  "sub": "user@domain.com",
  "read": [ "topic1/#", "topic2/#" ],
  "write": [ "topic1/#" ]
}
```

This token allows subscribing to all channels under `topic1` and `topic2`, and publishing to any topic under `topic1`.

Eventhub does not have an API for generating these tokens yet, so you must generate them in your own backend or through a JWT generator such as [jwt.io](https://jwt.io/).

Published messages can also be rate-limited per token by adding an `rlimit` field to the token; see [Rate limiting](./docs/rate-limiting.md).

### Key/value store

Most applications require some state to be stored.
Eventhub includes a simple key/value store separate from the pub/sub functionality.

The read/write ACLs defined in the JWT token determine which keys each client may access.

## Clients

* [JavaScript (Browser/Node.js)](https://github.com/olesku/eventhub-jsclient)
* [Python](https://github.com/olesku/eventhub-pyclient)
* [Swift (iOS 13+)](https://github.com/shtrihstr/EventHub)

### Implementing your own client

The Eventhub protocol is documented in [docs/protocol.md](./docs/protocol.md).

## Running the server

**Eventhub requires a Redis-compatible server with pub/sub and streams support (Redis 5.0+ or Valkey).**

### Configuration

Configuration is specified using the `--config` command-line flag.
An example configuration file is available at [eventhub.conf.example](./eventhub.conf.example).

All configuration options can also be set using [environment variables](https://en.wikipedia.org/wiki/Environment_variable) (lowercase or uppercase). If an option is set in both the config file and an environment variable, the environment variable takes precedence.

| Option name | Description | Default value |
| --- | --- | --- |
| `listen_port` | Port to listen on | `8080` |
| `worker_threads` | Number of worker threads | `0` (number of CPU cores) |
| `jwt_secret` | JWT token signing secret | `FooBarBaz` |
| `log_level` | Log level (`trace`, `debug`, `info`, `warn`, `error`) | `info` |
| `disable_auth` | Disable client authentication | `false` |
| `prometheus_metric_prefix` | Prefix for Prometheus metrics | `eventhub` |
| `enable_kvstore` | Enable key/value store functionality | `true` |
| `redis_host` | Redis host | `localhost` |
| `redis_port` | Redis port | `6379` |
| `redis_password` | Redis password | *(empty)* |
| `redis_prefix` | Prefix used for all Redis keys | `eventhub` |
| `redis_pool_size` | Number of Redis connections in pool | `5` |
| `enable_cache` | Enable retained cache for topics | `false` |
| `max_cache_length` | Maximum records stored in eventlog (`0` = no limit) | `1000` |
| `max_cache_request_limit` | Default returned cache result limit | `100` |
| `default_cache_ttl` | Default message TTL in seconds | `60` |
| `ping_interval` | WebSocket ping interval in seconds | `30` |
| `handshake_timeout` | Client handshake timeout in seconds | `5` |
| [`enable_sse`](./docs/sse.md) | Enable Server-Sent Events support | `false` |
| `enable_compression` | Enable WebSocket `permessage-deflate` compression | `true` |
| `enable_ssl` | Enable TLS/SSL listener | `false` |
| `ssl_listen_port` | Port to listen on for TLS/SSL requests | `8443` |
| `ssl_certificate` | Path to TLS/SSL certificate | *(empty)* |
| `ssl_private_key` | Path to TLS/SSL private key | *(empty)* |
| `ssl_ca_certificate` | Path to CA certificate | *(empty)* |
| `ssl_cert_auto_reload` | Reload TLS/SSL certificate when changed on disk | `false` |
| `ssl_cert_check_interval` | Interval in seconds to check for certificate changes | `300` |
| `disable_unsecure_listener` | Disable the unencrypted listener when SSL is enabled | `false` |

### Docker

The easiest way to get started is to use the prebuilt Docker image.

To run locally with authentication disabled (for testing), connecting to Redis on `my-redis-server.local`:

```sh
docker run --rm -e disable_auth=1 -e redis_host=my-redis-server.local -p 8080:8080 ghcr.io/olesku/eventhub:latest
```

Images are published to GitHub Container Registry as multi-arch (`linux/amd64` + `linux/arm64`) manifests at `ghcr.io/olesku/eventhub`, tagged per release (`vX.Y.Z`) with `latest` tracking the most recent stable release.

The repository also includes a [docker-compose.yml](./docker-compose.yml) that starts both Redis and Eventhub:

```sh
docker compose up
```

### Kubernetes (Helm)

A Helm chart is maintained in [`charts/eventhub`](./charts/eventhub) and published to GHCR as an OCI artifact. It deploys Eventhub together with a [Valkey](https://valkey.io/) backend:

```sh
helm install my-eventhub oci://ghcr.io/olesku/charts/eventhub \
  --set-string jwtSecret.value="$(openssl rand -hex 32)"
```

A JWT secret is required (the chart ships no default signing key). See the [chart README](./charts/eventhub/README.md) for configuration. The chart version tracks the Eventhub release version.

### Building from source

**Required libraries:**
* [Spdlog](https://github.com/gabime/spdlog)
* [Fmt](https://github.com/fmtlib/fmt)
* [Hiredis](https://github.com/redis/hiredis)
* [Redis-plus-plus](https://github.com/sewenew/redis-plus-plus)
* [OpenSSL](https://www.openssl.org/)
* [zlib](https://zlib.net/)

**Required tooling:**
* Git
* CMake
* Ninja
* Clang

```sh
git clone git@github.com:olesku/eventhub.git && \
mkdir build && \
cd build && \
cmake -GNinja -DSKIP_TESTS=1 .. && \
ninja
```

### Clustering

Eventhub can run as a cluster of multiple instances sharing the same data source. Redis is used for inter-instance communication, so you only need to configure each instance to point at the same Redis server.

### Metrics

Runtime metrics in [Prometheus](https://prometheus.io/) format are available at the `/metrics` endpoint.
JSON is available at `/metrics?format=json`.

## License

Eventhub is licensed under the MIT license. See [LICENSE](./LICENSE).
