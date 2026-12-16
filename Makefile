# Makefile for 4kZIP (c) 95 pascal — Compressor, Decompressor, Stub & Tools

CC      ?= gcc
CFLAGS  ?= -O3 -Wall -Wextra
NASM    ?= nasm

TARGETS  = compress_4kzip decompress_4kzip
STUBS    = 4kzip_stub.com 4kzip_stub_lean.com 4kzip_stub_8086.com 4kzip_stub_8086_lean.com

.PHONY: all stubs clean test

all: $(TARGETS)
stubs: $(STUBS)

compress_4kzip: compress_4kzip.c
	$(CC) $(CFLAGS) $< -o $@

decompress_4kzip: decompress_4kzip.c
	$(CC) $(CFLAGS) $< -o $@

stubs: $(STUBS)

4kzip_stub.com: 4kzip_stub.asm
	$(NASM) -f bin $< -o $@

4kzip_stub_lean.com: 4kzip_stub.asm
	$(NASM) -f bin -DLEAN $< -o $@

4kzip_stub_8086.com: 4kzip_stub.asm
	$(NASM) -f bin -DUSE_8086 $< -o $@

4kzip_stub_8086_lean.com: 4kzip_stub.asm
	$(NASM) -f bin -DUSE_8086 -DLEAN $< -o $@

test: all
	@printf '\xb4\x02\xb2\x21\xcd\x21\xb8\x00\x4c\xcd\x21' > /tmp/decoy.com
	./compress_4kzip < /tmp/decoy.com > /tmp/decoy.4kz
	./decompress_4kzip < /tmp/decoy.4kz > /tmp/decoy.out
	cmp /tmp/decoy.com /tmp/decoy.out && echo "Round-trip test: OK"
	@rm -f /tmp/decoy.com /tmp/decoy.4kz /tmp/decoy.out

clean:
	rm -f $(TARGETS) $(STUBS)
