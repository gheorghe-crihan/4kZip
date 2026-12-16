# 4kZIP (c) 95 pascal — Reverse-Engineered Packer & Decompressor

A complete, standalone open-source toolchain for the 1995 DOS 4K-intro executable packer **`4kZIP`**, reconstructed from its 16-bit x86 self-extracting `.COM` stub.

## Components

| File | Description |
| :--- | :--- |
| **`4kzip_stub.asm`** | Clean NASM-compatible 16-bit x86 source for the self-extracting `.COM` stub (`447` bytes standard, `431` bytes with `-DLEAN`). |
| **`gen_compress_4kzip.py`** | Python generator that writes **`compress_4kzip.c`** (15-bit hash-chain LZ77 matcher + 4-pass Viterbi DP optimal parser + `--lean` stub support). |
| **`decompress_4kzip.c`** | Portable C decompressor that auto-detects standard `.COM` stubs (`0x01BF`), `--lean` `.COM` stubs (`0x01AF`), and raw 4kZIP streams. |
| **`gzip_4kzip_conv.py`** | Lossless bidirectional bitstream transcoder between standard `.gz` (RFC 1951/1952) and 4kZIP streams/executables. |
| **`Makefile`** | Build targets for the C tools, NASM `.COM` stubs, and round-trip verification test. |

---

## Quick Start

### 1. Build the Compressor & Decompressor
```bash
make
```
*(If you don't have `compress_4kzip.c` extracted yet, `make` will automatically run `python3 gen_compress_4kzip.py` first.)*

### 2. Assemble the Standalone `.COM` Stubs (Optional)
If you have `nasm` installed, you can assemble the stub directly from `4kzip_stub.asm` instead of borrowing a stub from an existing packed `.COM`:
```bash
make stubs
```
This produces:
* `4kzip_stub.com` (`447` bytes, includes the `'4kZIP(c)95pascal'` signature)
* `4kzip_stub_lean.com` (`431` bytes, banner stripped)

### 3. Pack a DOS `.COM` Executable
```bash
# Standard self-extracting .COM (447-byte stub):
./compress_4kzip --stub 4kzip_stub.com < input.com > packed.com

# Lean self-extracting .COM (431-byte stub, saves 16 bytes):
./compress_4kzip --stub 4kzip_stub.com --lean < input.com > packed_lean.com

# Raw compressed stream (no stub):
./compress_4kzip < input.com > payload.4kz
```

### 4. Unpack Any 4kZIP `.COM` or Raw Stream
```bash
./decompress_4kzip < packed.com > unpacked.com
```

### 5. Convert Between Standard `.gz` and 4kZIP
```bash
# Convert a 4kZIP .COM or raw stream to standard GZIP:
python3 gzip_4kzip_conv.py 4k2gz packed.com output.gz

# Convert a standard GZIP file to a 4kZIP .COM:
python3 gzip_4kzip_conv.py gz24k input.gz packed.com --stub 4kzip_stub.com --lean
```

---

## Technical Format & Memory Limits

The 4kZIP format uses **DEFLATE (RFC 1951)** compression inside a stripped-down, size-coded single-block framing:
* **No container or block header:** Omits `zlib`/`gzip` headers, `BFINAL`/`BTYPE`, and `HCLEN` (hardcoded to 1 dynamic Huffman block with `HCLEN = 19`).
* **Pre-permuted code-length table:** Stores the 19 3-bit code-length lengths in sequential order (`0..18`) rather than RFC 1951's permutation order.
* **Pre-buffer zero-run matching:** Matches referencing negative offsets before `0x4000` (`distance > current_offset`) automatically emit `0x00` bytes.
* **64 KB DOS Segment Layout:**
  * `0x0100 – 0x02BE`: Decompressor stub
  * `0x02BF – 0x37FF`: Compressed bitstream (**max packed `.COM` size: `14,080` bytes**)
  * `0x3800 – 0x3E43`: Huffman trees & code-length workspace
  * `0x4000 – 0xFFEF`: Unpacked output buffer (**max unpacked `.COM` size: `~49,136` bytes**)
