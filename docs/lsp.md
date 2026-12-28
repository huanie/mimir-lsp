# MimIR Language Server

`mim-lsp` shows Mim compiler errors and warnings in any editor with language-server support.
It reports diagnostics only.

## Build

Install MimIR to a prefix first, then configure `mimir-lsp` against that prefix:

```sh
cmake -B build -DCMAKE_PREFIX_PATH=/path/to/mimir-prefix
cmake --build build
```

The binary lands in `build/bin/mim-lsp`.
You need the `lsp-framework` submodule, so clone with `--recursive` or run `git submodule update --init`.

### Tests and benchmarks

Tests are enabled by default (`-DMIM_LSP_BUILD_TESTS=ON`):

```sh
ctest --test-dir build --output-on-failure
```

To build the benchmark executable (`build/bin/mim-lsp-bench`):

```sh
cmake -B build -DCMAKE_PREFIX_PATH=/path/to/mimir-prefix -DMIM_LSP_BUILD_BENCH=ON -DMIM_SOURCE_DIR=/path/to/mimir
cmake --build build --target mim-lsp-bench
```

## Connect your editor

Point your editor's language-server client at `mim-lsp`, communicating over stdio, for `.mim` files.

The server handles one project per process.
It compiles an entry-point file and reads `mim.toml` from the project root for search paths and plugins.
By default the first `.mim` file you open becomes the entry point.
Set it yourself on the command line:

```sh
build/bin/mim-lsp path/to/main.mim
build/bin/mim-lsp --config path/to/mim.toml path/to/main.mim
```

Run `build/bin/mim-lsp --help` for all options.

## Diagnostics

Diagnostics update as you type, 300 ms after your last keystroke.
Change the delay with `--debounce <milliseconds>`.
Saving recompiles immediately.
Editing `mim.toml` also recompiles, if your editor reports file changes to the server.

The server compiles unsaved text for open files and reads every other file from disk.

## Optimization

The server skips optimization and backends.
`--optimize` turns them on.
Optimization runs only after a successful frontend check. The server runs it in a temporary directory and removes that directory on exit.
Backends can still start external tools or write to explicitly configured absolute paths.

## Editor settings

Pass settings in `initializationOptions` or send them later in `workspace/didChangeConfiguration`. Both accept a flat object or a `mim` object.

```json
{
  "mim": {
    "entryPoint": "src/main.mim",
    "configPath": "mim.toml",
    "debounce": 300,
    "optimize": false,
    "ascii": false,
    "peFuel": 1024,
    "forceLoad": false
  }
}
```

Relative paths use the workspace root, falling back to the server's startup directory. Supplied settings override command-line defaults. Omitted settings keep their previous values. Changing settings schedules a fresh compilation when an entry point is available.

- `entryPoint` selects the file to compile. By default the server uses the first opened Mim file.
- `configPath` selects a manifest. An empty string restores automatic discovery of the workspace's `mim.toml`.
- `debounce` sets the delay in milliseconds. Saving bypasses the delay.
- `optimize` enables optimization and backends.
- `ascii` requests ASCII compiler formatting.
- `peFuel` limits the nesting depth of partial evaluation.
- `forceLoad` allows loading plugins despite a version mismatch.
