#!/usr/bin/env python3
"""把 Emscripten --preload-file 生成的 .data 以 base64 内联进单文件 index.html。

SINGLE_FILE=1 只会内联 .wasm，不会内联 --preload-file 的 .data；运行时 Emscripten
会尝试 fetch('index.data')，在 file:// 协议下被浏览器 CORS 拦截。本脚本在链接后把
.data 内容注入外壳里 Module.getPreloadedPackage 的占位符，使其直接从内存提供给
MEMFS，并清理不再需要的 .data / 残留 .wasm，让 dist/ 只剩一个自包含 index.html。
"""
import base64
import os
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: inline_data.py <index.html> <index.data>")
    html_path, data_path = sys.argv[1], sys.argv[2]

    with open(html_path, "r", encoding="utf-8") as f:
        html = f.read()
    with open(data_path, "rb") as f:
        b64 = base64.b64encode(f.read()).decode("ascii")

    marker = "__COS_PRELOADED_DATA_B64__"
    count = html.count(marker)
    if count != 1:
        sys.exit(f"expected exactly 1 '{marker}' placeholder in {html_path}, found {count}")

    html = html.replace(marker, b64)
    with open(html_path, "w", encoding="utf-8") as f:
        f.write(html)

    os.remove(data_path)
    stale_wasm = os.path.join(os.path.dirname(html_path), "index.wasm")
    if os.path.exists(stale_wasm):
        os.remove(stale_wasm)


if __name__ == "__main__":
    main()
