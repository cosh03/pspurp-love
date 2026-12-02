#!/usr/bin/env python3
"""Checks the import table of a PSP executable (the ELF inside EBOOT.PBP, after psp-fixup-imports).

Every import stub must belong to exactly one library entry. When a library's stubs are not
contiguous, psp-fixup-imports assigns some of them to the wrong library or to none: the PSP never
links those functions and calling one crashes (the emulator may hide this).

Usage: check-imports.py <elf> <objdump>
"""
import struct, subprocess, sys

elf, objdump = sys.argv[1], sys.argv[2]
raw = open(elf, 'rb').read()
secs = {}
for line in subprocess.run([objdump, '-h', elf], capture_output=True, text=True).stdout.splitlines():
	p = line.split()
	if len(p) > 6 and p[0].isdigit():
		secs[p[1]] = (int(p[3], 16), int(p[5], 16), int(p[2], 16))

def read(addr, n):
	for va, off, size in secs.values():
		if va <= addr < va + size:
			return raw[off + addr - va:off + addr - va + n]
	return b''

stub_va, _, stub_size = secs['.sceStub.text']
covered = {}
_, off, size = secs['.lib.stub']
for i in range(0, size, 20):
	name_p, _, _, _, _, count, nid_p, stubs_p = struct.unpack('<IHHBBHII', raw[off + i:off + i + 20])
	name = read(name_p, 64).split(b'\0')[0].decode()
	for j in range(count):
		covered.setdefault(stubs_p + 8 * j, []).append(name)

bad = 0
for addr in range(stub_va, stub_va + stub_size, 8):
	libs = covered.get(addr, [])
	if len(libs) != 1:
		print(f'stub {addr:#010x}: listed in {libs or "no library"}')
		bad += 1
if bad:
	sys.exit(f'{bad} of {stub_size // 8} imports are not linked correctly')
print(f'imports ok: {stub_size // 8} stubs, each in exactly one library')
