# Examples

The examples are intentionally small, build against the installed/public API,
and are compiled with `UVCPP_BUILD_EXAMPLES=ON`. They are not part of the
library target.

## Build the examples

```bash
cmake -S . -B build-examples \
  -DCMAKE_BUILD_TYPE=Release \
  -DUVCPP_BUILD_EXAMPLES=ON \
  -DUVCPP_BUILD_WEBAPP=ON \
  -DUVCPP_BUILD_ORM=ON \
  -DUVCPP_ENABLE_ZLIB=ON
cmake --build build-examples --parallel
```

The example targets appear under `build-examples/examples/`:

| Target | Source | Requires | What it shows |
|---|---|---|---|
| `webapp_demo` | [`examples/webapp_demo.cpp`](https://github.com/Antruly/libuvcpp/blob/master/examples/webapp_demo.cpp) | `UVCPP_BUILD_WEBAPP=ON` | Routes, middleware, static files, async handlers and WebSocket echo |
| `orm_crud` | [`examples/orm_crud/main.cpp`](https://github.com/Antruly/libuvcpp/blob/master/examples/orm_crud/main.cpp) | `UVCPP_BUILD_ORM=ON` plus a SQLite backend | Model definition and create/read/update/delete through the single-table ORM |

## `webapp_demo`

`webapp_demo` is both a runnable example and a self-check. With no arguments it
starts an app on port `0`, connects its own HTTP and WebSocket clients, runs a
set of assertions and exits with `0` when every check passes:

```bash
./build-examples/examples/webapp_demo
```

To run it as a normal service:

```bash
./build-examples/examples/webapp_demo --serve 8080
```

Use `--static <dir>` to point static file serving at a directory other than
`./public`. The interesting part is not the command line; it is the way the
example wires routes, middleware, async work and a WebSocket in one file. See
the [WebApp guide](../webapp-guide.md) for the full framework contract.

## `orm_crud`

`orm_crud` demonstrates a single-table model and the synchronous repository API
against SQLite. It is useful when you want the smallest complete ORM example
without a web server:

```bash
./build-examples/examples/orm_crud/orm_crud
```

The actual executable name is `orm_crud`; the exact SQLite path and schema are
printed by the example at startup. For the model metadata, dialect rules and
async API, see the [ORM guide](../orm-guide.md).

## Adding an example

An example must:

1. Build from the public headers, not private implementation headers.
2. Be small enough to read in one sitting and named after the feature it shows.
3. Have a comment at the top saying what it demonstrates and how to run it.
4. Compile with `UVCPP_BUILD_EXAMPLES=ON` in CI. A snippet that is not compiled
   is prose, not an example.

If an example needs a server or a database, make the self-check mode the
default and the long-running service mode an explicit flag, as `webapp_demo`
does.
