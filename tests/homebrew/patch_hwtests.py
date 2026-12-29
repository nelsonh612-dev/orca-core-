#!/usr/bin/env python3
"""Points Dolphin's hardware tests (github.com/dolphin-emu/hwtests) at Orca's debug
port instead of the network: the tests send their results over TCP to a PC, Orca
has no network. Output goes one character at a time to physical 0x0E000008
(uncached 0xCE000008); at the end the totals are printed and the program stops
through 0xCE000004 (tools/orca_homebrew.cpp). Usage: patch_hwtests.py HWTESTS_DIR"""
import pathlib
import sys

p = pathlib.Path(sys.argv[1]) / "Common" / "hwtests.cpp"
s = p.read_text()


def swap(old, new):
    global s
    if old not in s:
        sys.exit(f"patch_hwtests: not found: {old[:60]!r}")
    s = s.replace(old, new, 1)


swap("  net_send(client_socket, buffer, len, 0);",
     "  for (int i = 0; i < len; ++i) *(volatile unsigned int*)0xCE000008u = (unsigned char)buffer[i];")
start = s.index("void network_init()")
end = s.index("void network_shutdown()")
s = s[:start] + 'void network_init()\n{\n  network_printf("Hello world!\\n");\n}\n\n' + s[end:]
swap("  net_close(client_socket);\n  net_close(server_socket);",
     "  report_test_results();\n  *(volatile unsigned int*)0xCE000004u = 0;")
p.write_text(s)
print("patched", p)
