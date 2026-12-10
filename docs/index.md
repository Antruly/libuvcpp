---
hide:
  - navigation
  - toc
---

<div class="hero" markdown>

<img src="assets/logo-horizontal-white.svg" alt="libuvcpp" class="hero-logo">

# Developer documentation

One event-loop API for TCP, UDP, HTTP, WebSocket, HTTP/2, HTTP/3, QUIC,
databases and the WebApp framework.

<div class="hero-actions">
  <a class="hero-button hero-button--primary" href="build-guide/">Build libuvcpp</a>
  <a class="hero-button" href="lowlevel-guide/">Start with the event loop</a>
  <a class="hero-button" href="api/">Browse types</a>
</div>

<p class="hero-version"><strong>Current release:</strong> v1.15.0 · C++11 · MIT</p>

</div>

## Find your path

<div class="feature-grid" markdown>

<a class="feature-card" href="build-guide/">
  <span class="feature-kicker">01 · Build</span>
  <strong>Build from source</strong>
  <span>CMake options, presets, dependency matrix and a release-shaped build.</span>
</a>

<a class="feature-card" href="lowlevel-guide/">
  <span class="feature-kicker">02 · Core</span>
  <strong>Event loop and handles</strong>
  <span>Loops, timers, async work, streams and the ownership rules behind them.</span>
</a>

<a class="feature-card" href="net-guide/">
  <span class="feature-kicker">03 · Network</span>
  <strong>TCP and UDP</strong>
  <span>Servers, clients, socket handoff and the low-level network read path.</span>
</a>

<a class="feature-card" href="web-http-guide/">
  <span class="feature-kicker">04 · Web</span>
  <strong>HTTP and WebSocket</strong>
  <span>HTTP/1.1 server and client, WebSocket connections, static files and routing.</span>
</a>

<a class="feature-card" href="http2-guide/">
  <span class="feature-kicker">05 · Protocols</span>
  <strong>HTTP/2, HTTP/3 and QUIC</strong>
  <span>Streams, flow control, TLS prerequisites and the supported protocol surface.</span>
</a>

<a class="feature-card" href="db-guide/">
  <span class="feature-kicker">06 · Data</span>
  <strong>Databases and data types</strong>
  <span>Async database access, connection pools, ORM, MongoDB, Redis and JSON.</span>
</a>

</div>

## Documentation map

| Area | Start here | What it covers |
|---|---|---|
| Build and integrate | [Build guide](build-guide.md) · [Compatibility](compatibility.md) | CMake switches, presets, package layout, platform matrix |
| Core runtime | [Event loop](lowlevel-guide.md) · [Multi-loop](multiloop-design.md) · [Memory pool](expand-guide.md) | Handles, ownership, thread affinity, page allocator |
| Networking | [TCP / UDP](net-guide.md) · [SOCKS5](socks5-guide.md) · [TLS](ssl-guide.md) | Servers, clients, handoff, proxy and TLS configuration |
| Web | [HTTP](web-http-guide.md) · [WebSocket](web-ws-guide.md) · [WebApp](webapp-guide.md) | Server/client APIs, routing, middleware, static files |
| Protocols | [HTTP/2](http2-guide.md) · [HTTP/3](http3-guide.md) · [QUIC](quic-guide.md) · [gRPC](grpc-guide.md) | Streams, flow control, TLS, WSDL/SOAP and C ABI |
| Data | [Database](db-guide.md) · [ORM](orm-guide.md) · [MongoDB](mongodb-guide.md) · [Redis](redis-guide.md) | Pools, async queries, raw results, models and JSON |
| Types | [Type index](api/index.md) | Public type groups, threading, lifetime and the matching guide |
| Test and ship | [Testing](testing-guide.md) · [CI](ci-guide.md) · [Release](release-process.md) | Test layers, gates, packaging and release checklist |

## Examples and tests

The repository ships runnable examples and a large functional test suite. The
[examples page](examples/index.md) explains how to build each example and what
it demonstrates. The [testing guide](testing-guide.md) describes the three test
layers, exit-code conventions, skipped modules and the mutation probes used for
the riskiest paths.

## Versioning

This site is generated from the tagged release source, not from every commit on
`master`. The version shown above is the release the documentation was built
from; unreleased changes in the repository are intentionally not published
here. For the complete history, see [CHANGELOG.md](https://github.com/Antruly/libuvcpp/blob/master/CHANGELOG.md).
