#!/usr/bin/env python3
"""Minimal zero-dependency mock implementation of the Lambent CLI plugin protocol.

Allows anyone to build, register, and end-to-end test `lambent_plugin.cpp` against FTLC
without needing the external Lambent compiler binary installed. Implements:
  - `build <in.lmb> --emit cpp23 --cpp-plugin-mode --cpp-ns lambent::<mod> --out <out.cpp> --json`
  - `build <in.lmb> --emit ptx-ast --out <out.ptx>`
  - `facts <in.lmb> --json`
"""

from __future__ import annotations

import json
import sys
from pathlib import Path


def parse_args(argv: list[str]) -> tuple[str, str, dict[str, str]]:
    if len(argv) < 2:
        raise SystemExit(2)
    verb = argv[0]
    src_path = argv[1]
    opts: dict[str, str] = {}
    i = 2
    while i < len(argv):
        tok = argv[i]
        if tok in ("--emit", "--cpp-ns", "--out"):
            if i + 1 >= len(argv):
                raise SystemExit(2)
            opts[tok] = argv[i + 1]
            i += 2
        elif tok in ("--cpp-plugin-mode", "--json"):
            opts[tok] = "1"
            i += 1
        else:
            i += 1
    return verb, src_path, opts


def find_parse_error(src: str) -> dict[str, object] | None:
    for idx, line in enumerate(src.splitlines(), start=1):
        pos = line.find("+ ;")
        if pos != -1:
            return {
                "stage": "parse",
                "code": "missing_let_init",
                "symbol": "y",
                "message": "expected expression after `+`",
                "hint": "provide right-hand operand",
                "line": idx,
                "col": pos + 3,
            }
        if "extern " in line:
            col = line.find("extern ") + 1
            return {
                "stage": "systems_check",
                "code": "kernel_plane_violation",
                "symbol": "extern_io",
                "message": "extern declarations are forbidden in compute kernels",
                "hint": "move I/O outside kernel",
                "line": idx,
                "col": col,
            }
    return None


def emit_cpp_plugin(src: str, full_ns: str) -> str:
    mod_name = full_ns.split("::")[-1]
    funcs: list[str] = []

    if "fn horner_cubic(" in src:
        funcs.append(
            "inline int64_t horner_cubic(int64_t x) noexcept {\n"
            "  return ((2 * x + 3) * x + 4) * x + 5;\n"
            "}\n"
        )

    if "fn saxpy_bias(" in src:
        funcs.append(
            "inline int32_t saxpy_bias_range(float* out, const float* x, const float* y, float a, float b, size_t n, size_t start, size_t end) noexcept {\n"
            "  if (n > 4096U || start > end || end > n) return 1;\n"
            "  const uintptr_t oa = reinterpret_cast<uintptr_t>(out);\n"
            "  const uintptr_t oe = oa + n * sizeof(float);\n"
            "  const uintptr_t xa = reinterpret_cast<uintptr_t>(x);\n"
            "  const uintptr_t xe = xa + n * sizeof(float);\n"
            "  const uintptr_t ya = reinterpret_cast<uintptr_t>(y);\n"
            "  const uintptr_t ye = ya + n * sizeof(float);\n"
            "  if ((oa != xa && oa < xe && xa < oe) || (oa != ya && oa < ye && ya < oe)) return 2;\n"
            "  for (size_t i = start; i < end; ++i) out[i] = a * x[i] + y[i] + b;\n"
            "  return 0;\n"
            "}\n"
            "inline int32_t saxpy_bias(float* out, const float* x, const float* y, float a, float b, size_t n) noexcept {\n"
            "  return saxpy_bias_range(out, x, y, a, b, n, 0U, n);\n"
            "}\n"
            "inline int32_t saxpy_bias_mt(float* out, const float* x, const float* y, float a, float b, size_t n, uint32_t threads) noexcept {\n"
            "  (void)threads;\n"
            "  return saxpy_bias_range(out, x, y, a, b, n, 0U, n);\n"
            "}\n"
        )

    if "fn lcg_1b(" in src:
        ca, cb, sa, sb, steps = 1, 0, 1664525, 1013904223, 1_000_000_000
        while steps > 0:
            if steps & 1:
                cb = (sa * cb + sb) & 0xFFFFFFFF
                ca = (sa * ca) & 0xFFFFFFFF
            sb = (sa * sb + sb) & 0xFFFFFFFF
            sa = (sa * sa) & 0xFFFFFFFF
            steps >>= 1
        funcs.append(
            f"inline uint32_t lcg_1b(uint32_t x) noexcept {{\n"
            f"  return static_cast<uint32_t>({ca}ULL * static_cast<uint64_t>(x) + {cb}ULL);\n"
            f"}}\n"
        )

    if "fn vec_add(" in src:
        funcs.append(
            "inline int32_t vec_add(float* out, const float* x, const float* y, size_t n) noexcept {\n"
            "  if (n > 64U) return 1;\n"
            "  for (size_t i = 0; i < n; ++i) out[i] = x[i] + y[i];\n"
            "  return 0;\n"
            "}\n"
        )

    if "fn scale2(" in src:
        funcs.append(
            "inline int64_t scale2(int64_t x) noexcept { return x * 2; }\n"
        )

    if not funcs:
        funcs.append("inline int64_t mock_identity(int64_t x) noexcept { return x; }\n")

    body = "\n".join(funcs)
    return (
        f"namespace lambent {{\n"
        f"namespace {mod_name} {{\n"
        f"namespace _lb_detail {{\n"
        f"inline constexpr uint32_t k_mock_abi_version = 1U;\n"
        f"}} // namespace _lb_detail\n"
        f"{body}"
        f"}} // namespace {mod_name}\n"
        f"}} // namespace lambent\n"
    )


def main() -> int:
    verb, src_path, opts = parse_args(sys.argv[1:])
    src = Path(src_path).read_text(encoding="utf-8")

    err = find_parse_error(src)
    if err is not None:
        print(json.dumps({"ok": False, "diagnostics": [err]}))
        return 1

    if verb == "facts":
        has_iter = "iterate(" in src
        print(json.dumps({"ok": True, "mock": True, "recurrence_collapsed": has_iter}))
        return 0

    if verb == "build":
        emit = opts.get("--emit", "")
        out_path = opts.get("--out", "")
        if emit == "cpp23":
            ns = opts.get("--cpp-ns", "lambent::module")
            cpp_text = emit_cpp_plugin(src, ns)
            Path(out_path).write_text(cpp_text, encoding="utf-8")
            print(json.dumps({"ok": True, "emit": "cpp23", "bytes": len(cpp_text)}))
            return 0
        if emit == "ptx-ast":
            ptx_text = (
                ".version 8.7\n"
                ".target sm_120\n"
                ".address_size 64\n"
                "// mock PTX payload emitted by tests/mock_lambent.py\n"
            )
            Path(out_path).write_text(ptx_text, encoding="utf-8")
            return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
