# `lambent-ftlc-plugin`

An external-compiler **FTLC** plugin (`FTLC_PLUGIN("lambent")`) that integrates compute-kernel compilation directly into C++23 via FTLC's `.providers` (`__import("*.lmb")`) and `.literals` (``lambent`...` ``) hooks — with exact FTLC line/column diagnostics, zero-`#` C++23 codegen, multi-module namespace isolation, and compile-time embedded GPU PTX + JSON metadata.

Verified end-to-end against **FTLC `0.5.10`** (`x64-linux`).

> **Standalone & Runnable Today:** Lambent itself is a separate compute-compiler project (currently in a private repository while its baremetal runtime is being integrated into another OS/compiler stack). This repository includes a zero-dependency mock backend (`tests/mock_lambent.py`) implementing the exact CLI plugin protocol so anyone can build `lambent-cxx` against FTLC `0.5.10+` and run the full end-to-end smoke suite immediately.

---

## What This Plugin Exercises in FTLC's Plugin API

`lambent_plugin.cpp` registers `FTLC_PLUGIN("lambent")` without modifying any tracked file inside FTLC's source tree:

- **Whole-module provider (`__import("module.lmb")`)** — Invokes the backend compiler with `--emit cpp23 --cpp-plugin-mode --cpp-ns lambent::<mod>` and emits `namespace lambent::<mod>` containing compiled scalar/buffer/`_range`/`_mt` C++23 functions plus `inline constexpr` `k_has_ptx`, `k_ptx`, `k_ptx_len`, `k_ptx_sha256`, and `k_facts_json`.
- **Inline code literals (``lambent`...` ``)** — Wraps emitted `_lb_detail` helpers and exported `static` methods inside an immediately-invoked `constexpr` lambda returning a local `Module` struct usable at file or function scope with zero global namespace pollution.
- **Post-preprocessor zero-`#` guard** — Verifies that generated C++23 contains zero `#` directives before passing code to `out.code(...)`, declaring all required C++23/POSIX headers once via `.support_headers = {"atomic", "bit", "cmath", "cstddef", "cstdint", "cstring", "pthread.h", "thread"}`.
- **Exact FTLC line/column diagnostics** — Translates structured JSON diagnostics (`stage`, `code`, `symbol`, `message`, `hint`, `line`, `col`) back to byte offsets and token lengths in both `.lmb` files (`bad_import.lmb:3:17`) and inline C++ literals (`bad_inline_diag.cpp:6:17`), preserving FTLC caret spans and expansion notes.
- **Multi-module isolation** — Scopes `_lb_detail` per imported module or inline literal struct so multiple `__import("*.lmb")` declarations in one translation unit compile with zero symbol collisions.
- **Thread-safe, exception-free, shell-free subprocess execution** — Uses POSIX `pipe` + `fork` + `execv` + `poll` + `waitpid` (`16 MiB` pipe cap, `60 s` timeout, `O_CLOEXEC`) with `mkdtemp` RAII cleanup (`0` leaked temp dirs).
- **Out-of-tree FTLC build (`build.sh`)** — Stages `ftlc_plugins.inc` in a temporary include directory ahead of `-Iplugins`, so `$FTLC_DIR` remains 100% unmodified.

---

## Quickstart (FTLC 0.5.10+)

### 1. Prerequisites

- Installed `ftlc` (`0.5.10+`, e.g., `curl -fsSL https://ftlc.sh | bash`)
- Matching FTLC source checkout (`ftlc-0.5.10-src.tar.gz` or `git clone https://github.com/rysana-os/ftlc`)
- Python 3 (only for the included `tests/mock_lambent.py` smoke test; not needed when using a real `lambent` binary)

### 2. Build `lambent-cxx`

```sh
FTLC_DIR=/path/to/ftlc-0.5.10 ./build.sh
```

Useful environment overrides:
- `FTLC=/path/to/ftlc` — bootstrap `ftlc` binary (default: `ftlc` on `PATH`)
- `FTLC_DIR=/path/to/ftlc-src` — FTLC source tree (default: `./ftlc` or `../ftlc`)
- `LAMBENT_BIN=/path/to/lambent` — optional default backend path baked in (always overridable at runtime via `LAMBENT_BIN` or `PATH`)
- `OUT_BIN=/path/to/lambent-cxx` — output binary path (default: `./lambent-cxx`)

### 3. Run the End-to-End Smoke Suite

```sh
# Zero-dependency run using tests/mock_lambent.py
./tests/smoke_test.sh

# Or run against a real `lambent` compiler binary
LAMBENT_BIN=/path/to/lambent ./tests/smoke_test.sh
```

### Example Usage in C++23

```cpp
__import("math_kernels.lmb");

constexpr auto k_inline = lambent`
  fn lcg_1b(x: u32) -> u32 {
    iterate(x, 1000000000) { s => 1664525 * s + 1013904223 }
  }
`;

static_assert(lambent::math_kernels::k_has_ptx);
static_assert(k_inline.k_has_ptx);

int main() {
    auto y = lambent::math_kernels::horner_cubic(3); // 98
    auto s = k_inline.lcg_1b(42U);                   // O(1) collapsed
    return (y == 98 && s == 1124581930U) ? 0 : 1;
}
```

Compile with:

```sh
./lambent-cxx -std=c++23 -O3 -ffp-contract=off examples/inline_and_import.cpp -o inline_and_import
```

---

## Backend CLI Protocol (`LAMBENT_BIN`)

Any external compiler binary or adapter can plug into `lambent_plugin.cpp` by implementing three invocations (see `tests/mock_lambent.py` for a 130-line reference implementation):

1. **Required C++23 codegen:**
   ```sh
   $LAMBENT_BIN build <mod.lmb> --emit cpp23 --cpp-plugin-mode --cpp-ns lambent::<mod> --out <mod.cpp> --json
   ```
   - Emits valid zero-`#` C++23 wrapped in `namespace lambent { namespace <mod> { namespace _lb_detail { ... } // namespace _lb_detail ... } // namespace <mod> } // namespace lambent`.
   - On failure, exits non-zero and prints `{"diagnostics":[{"stage":"...","code":"...","symbol":"...","message":"...","hint":"...","line":N,"col":M}]}`.
2. **Optional GPU PTX embedding (best-effort):**
   ```sh
   $LAMBENT_BIN build <mod.lmb> --emit ptx-ast --out <mod.ptx>
   ```
3. **Optional metadata JSON (best-effort):**
   ```sh
   $LAMBENT_BIN facts <mod.lmb> --json
   ```

---

## Measured Results on FTLC `0.5.10` (With Real Lambent Compiler)

Tested on `x86_64` Linux (20-core Intel CPU) with `ftlc 0.5.10 (x64-linux)` and `-std=c++23 -O3 -ffp-contract=off -Wall -Werror`:

| Workload | Cold Compile (`FTLC_NOCACHE=1`) | Static ELF Size | Runtime Result |
| --- | ---: | ---: | --- |
| Inline literals (Horner + `10^9`-step LCG collapse + 4096-elem MT SAXPY) | `182.5 ms` | `99,072 B` | `lcg_1b = 1.379 ns/call`, `max_err = 0` |
| `__import` 2D N-Body Particle-Life (`N=2048`, 120 frames, 20T CPU + embedded PTX) | `95.6 ms` | `187,776 B` | `123.55 FPS` CPU / `997.04 FPS` E2E on RTX 5070 Ti (`0` bit mismatches) |
| `__import` 154-Byte Spectral MNIST (`10,000` real `t10k` digits, 20T CPU + embedded PTX) | `100.2 ms` | `190,912 B` | `9,511/10,000` (`95.11%`), `31,322 img/s` CPU (`0` GPU mismatches) |
| Multi-module `__import` (two `.lmb` modules in one TU) | `162.7 ms` | — | `0` symbol collisions, `0` leaked temp dirs |

*(Upgrading from FTLC `0.5.4` to `0.5.10` required zero edits to `lambent_plugin.cpp` and cut cold compile times by 21%–27% across all three showcase translation units.)*

---

## License & Trademarks

- Licensed under the **MIT License** ([LICENSE](LICENSE)).
- FTLC is a trademark of Rysana, Inc. This project is an independent third-party plugin for FTLC and names its built binary `lambent-cxx` rather than `ftlc`.
