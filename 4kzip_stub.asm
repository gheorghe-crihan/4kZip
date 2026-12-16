; =============================================================================
; 4kZIP (c) 95 pascal — 16-bit x86 Self-Extracting .COM Decompressor Stub
; =============================================================================
; Assemble with NASM:
;   nasm -f bin 4kzip_stub.asm -o 4kzip_stub.com
;   nasm -f bin -DLEAN 4kzip_stub.asm -o 4kzip_stub_lean.com
;   nasm -f bin -DUSE_8086 4kzip_stub.asm -o 4kzip_stub_8086.com
;   nasm -f bin -DUSE_8086 -DLEAN 4kzip_stub.asm -o 4kzip_stub_8086_lean.com
;
; Memory Map (CS = DS = ES):
;   0x0100 - 0x02BE : Decompressor code + banner
;   0x02BF - 0x37FF : Compressed bitstream (first 4 bytes = bit_reservoir)
;   0x3800 - 0x3C7F : Main (Literal/Length) Huffman tree (1152 B)
;   0x3C80 - 0x3CFF : Distance Huffman tree (128 B)
;   0x3D00 - 0x3E3F : Unpacked code-length table (320 B)
;   0x3E40 - 0x3E43 : num_literal_codes (word), num_dist_codes (word)
;   0x4000 - 0xFFEF : Unpacked output buffer + 4-byte relocate stub
; =============================================================================

BITS 16

%ifdef USE_8086
CPU 8086
%else
CPU 386
%endif

ORG 0x0100

%define MAIN_TREE         0x3800
%define DIST_TREE         0x3C80
%define CODE_LENGTHS      0x3D00
%define NUM_LITERAL_CODES 0x3E40
%define NUM_DIST_CODES    0x3E42
%define OUT_BUFFER        0x4000

start:
    cld

    ; 1. Read dynamic block header counts (HLIT and HDIST)
    mov     cl, 5
    call    read_bits
    add     ax, 257
    mov     [NUM_LITERAL_CODES], ax

    mov     cl, 5
    call    read_bits
    inc     ax
    mov     [NUM_DIST_CODES], ax

    ; 2. Read 19 x 3-bit code-length code lengths (pre-ordered 0..18)
    mov     di, CODE_LENGTHS
    lea     dx, [di + 19]
.read_cl_loop:
    mov     cl, 3
    call    read_bits
    stosb
    cmp     di, dx
    jnz     .read_cl_loop

    ; Build Code-Length Huffman tree in MAIN_TREE
    mov     dx, MAIN_TREE
    mov     si, CODE_LENGTHS
    mov     bp, 19
    xor     cl, cl
    call    build_huffman_node

    ; 3. Unpack HLIT + HDIST code lengths using RLE symbols 16, 17, 18
    mov     di, si
    mov     dx, di
    add     dx, [NUM_LITERAL_CODES]
    add     dx, [NUM_DIST_CODES]

.unpack_lengths_loop:
    mov     bx, MAIN_TREE
    call    decode_huffman_symbol
    mov     al, bl
    mov     cx, 1

    cmp     al, 16
    jnz     .check_sym_17
    mov     cl, 2
    call    read_bits
    mov     cx, ax
    add     cl, 3
    mov     al, [di - 1]
    jmp     short .emit_rle

.check_sym_17:
    cmp     al, 17
    jnz     .check_sym_18
    mov     cl, 3
    call    read_bits
    mov     cx, ax
    add     cl, 3
    xor     al, al
    jmp     short .emit_rle

.check_sym_18:
    cmp     al, 18
    jnz     .emit_rle
    mov     cl, 7
    call    read_bits
    mov     cx, ax
    add     cl, 11
    xor     al, al

.emit_rle:
    rep     stosb
    cmp     di, dx
    jb      .unpack_lengths_loop

    ; 4. Build Literal/Length tree and Distance tree
    mov     dx, MAIN_TREE
    mov     bp, [NUM_LITERAL_CODES]
    call    build_huffman_node

    mov     dx, DIST_TREE
    add     si, bp
    mov     bp, [NUM_DIST_CODES]
    call    build_huffman_node

    ; 5. Main LZ77 + Huffman decompression loop
    mov     di, OUT_BUFFER

.decode_loop:
    mov     bx, MAIN_TREE
    call    decode_huffman_symbol
    mov     ax, bx

    cmp     ax, 265
    jb      .check_literal_or_eob
    cmp     ax, 285
    jz      .len_max_258

    mov     cx, ax
    sub     cx, 261
    shr     cx, 1
    shr     cx, 1
    dec     bx
    and     bx, 3
    add     bx, 4
    shl     bx, cl
    call    read_bits
    add     ax, bx
    add     ax, 30

.len_max_258:
    add     ax, 227

.check_literal_or_eob:
    cmp     ax, 256
    jnb     .check_eob
    stosb
    jmp     short .decode_loop

.check_eob:
    jnz     .decode_match

    ; End-of-Block (symbol 256): write `rep movsb; ret` after OUT_BUFFER,
    ; copy unpacked payload down to 0x0100, and jump to 0x0100.
    push    ax                          ; Return target: 0x0100
    push    di                          ; Stub target: end of OUT_BUFFER
    mov     si, OUT_BUFFER
    mov     cx, di
    sub     cx, si                      ; CX = unpacked payload length
%ifdef USE_8086
    mov     word [di], 0xA4F3           ; F3 A4 = `rep movsb`
    mov     byte [di + 2], 0xC3         ; C3    = `ret`
%else
    mov     dword [di], 0x00C3A4F3      ; F3 A4 C3 = `rep movsb; ret`
%endif
    mov     di, ax                      ; DI = 0x0100
    ret

.decode_match:
    mov     cx, ax
    sub     cx, 254                     ; CX = match length (3..258)
    push    cx

    mov     bx, DIST_TREE
    call    decode_huffman_symbol
    cmp     bx, 4
    jb      .copy_match

    mov     cx, bx
    shr     cx, 1
    dec     cx
    and     bx, 1
    add     bx, 2
    shl     bx, cl
    call    read_bits
    add     bx, ax

.copy_match:
    pop     cx
    mov     si, di
    sub     si, bx
    dec     si
    cmp     si, OUT_BUFFER
    jnb     .do_movsb

    ; Pre-buffer zero-padding when match references negative offset < OUT_BUFFER
    xchg    bx, cx
    mov     cx, OUT_BUFFER
    sub     cx, si
    add     si, cx
    xor     al, al
    rep     stosb
    xchg    cx, bx
    sub     cx, bx

.do_movsb:
    rep     movsb
    jmp     .decode_loop

; -----------------------------------------------------------------------------
; read_bits: Extract CL bits (LSB-first) from bit_reservoir into AX
; -----------------------------------------------------------------------------
read_bits:
    xchg    si, [stream_ptr]
    mov     ax, 1
    shl     ax, cl
    dec     ax
    and     ax, [bit_reservoir]

%ifdef USE_8086
    ; 16-bit 8086 path: shift 32-bit reservoir right by CL bits using DX:BX
    push    bx
    push    dx
    push    cx
    mov     bx, [bit_reservoir]
    mov     dx, [bit_reservoir + 2]
    xor     ch, ch
    jcxz    .shift_done
.shift_loop:
    shr     dx, 1
    rcr     bx, 1
    loop    .shift_loop
.shift_done:
    mov     [bit_reservoir], bx
    mov     [bit_reservoir + 2], dx
    pop     cx
    pop     dx
    pop     bx

    sub     [bits_remaining], cl
    ja      .done

.refill:
    push    ax
    push    bx
    push    dx
    xor     bx, bx
    lodsb
    mov     bl, al
    xor     dx, dx
    mov     cl, [bits_remaining]
    add     cl, 24
    xor     ch, ch
    jcxz    .shl_done
.shl_loop:
    shl     bx, 1
    rcl     dx, 1
    loop    .shl_loop
.shl_done:
    or      [bit_reservoir], bx
    or      [bit_reservoir + 2], dx
    pop     dx
    pop     bx
    pop     ax
    sub     byte [bits_remaining], 248  ; Equivalent to +8
    jle     .refill
%else
    ; 32-bit 386+ path
    shr     dword [bit_reservoir], cl
    sub     [bits_remaining], cl
    ja      .done

.refill:
    push    ax
    xor     eax, eax
    lodsb
    mov     cl, [bits_remaining]
    add     cl, 24
    shl     eax, cl
    or      [bit_reservoir], eax
    pop     ax
    sub     byte [bits_remaining], 248  ; Equivalent to +8
    jle     .refill
%endif

.done:
    xchg    si, [stream_ptr]
    ret

; -----------------------------------------------------------------------------
; Recursive Canonical Huffman Tree Builder (Fall-through DFS)
;   find_or_alloc_node falls through into build_huffman_node on miss
; -----------------------------------------------------------------------------
find_or_alloc_node:
    xor     bx, bx
.search_loop:
    cmp     [bx + si], cl
    jz      found_leaf
    inc     bx
    cmp     bx, bp
    jnz     .search_loop
    ; Fall through on miss to allocate internal branch node at depth CL + 1

build_huffman_node:
    push    di
    mov     di, dx
    add     dx, 4
    inc     cl
    call    find_or_alloc_node
    stosw
    call    find_or_alloc_node
    stosw
    dec     cl
    mov     ax, di
    sub     ax, 4
    pop     di
    ret

found_leaf:
    mov     byte [bx + si], 0
    mov     ax, bx
    or      ax, 0x8000
    ret

; -----------------------------------------------------------------------------
; decode_huffman_symbol: Walk tree at BX until leaf bit 15 (0x8000) is set
; -----------------------------------------------------------------------------
decode_huffman_symbol:
    mov     cl, 1
    call    read_bits
    add     bx, ax
    add     bx, ax
    mov     bx, [bx]
    test    bx, bx
    jns     decode_huffman_symbol
    and     bx, 0x7FFF
    ret

; -----------------------------------------------------------------------------
; Stub State & Preloaded Reservoir Slot
; -----------------------------------------------------------------------------
bits_remaining  db 8
stream_ptr      dw bit_reservoir + 4

%ifndef LEAN
banner          db '4kZIP(c)95pascal'
%endif

; The compressor appends the compressed bitstream immediately here:
; first 4 bytes populate `bit_reservoir`, byte 5+ is read via `stream_ptr`.
bit_reservoir:
