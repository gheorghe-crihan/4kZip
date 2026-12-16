#include <execinfo.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Global bitstream state (read_bits)                                        */
/* ------------------------------------------------------------------------- */

static const uint8_t *stream_ptr     = NULL;
static const uint8_t *stream_end     = NULL;
static uint32_t       bit_reservoir  = 0;
static int            bits_remaining = 0;

/* ------------------------------------------------------------------------- */
/* Global tables and buffers (DS-based addresses in the original)            */
/* ------------------------------------------------------------------------- */

struct huff {
    uint16_t num_literal_codes;
    uint16_t num_dist_codes;
    uint8_t  code_lengths[19 + 288 + 32];
    uint16_t main_tree[1024];
    uint16_t dist_tree[128];
    uint8_t  out_buffer[65536];
};

static struct huff h;
static uint8_t in_buffer[65536];
static size_t  input_len = 0;

/* ------------------------------------------------------------------------- */
/* Dynamic Stub Detection & Bitstream Initialization                         */
/* ------------------------------------------------------------------------- */

static size_t detect_4kzip_reservoir_offset(const uint8_t *buf, size_t len) {
    /*
     * Scans for the stub state signature:
     *   [bits_remaining = 0x08] [stream_ptr_lo] [stream_ptr_hi] [optional "4kZIP(c)95pascal"]
     * Works identically for 386 stubs (0x01AC), 8086 stubs (~0x01C5), standard, or --lean.
     */
    size_t scan_limit = (len < 1024) ? len : 1024;
    for (size_t off = 0x0150; off + 7 <= scan_limit; off++) {
        if (buf[off] != 0x08) continue;

        uint16_t sptr = (uint16_t)buf[off + 1] | ((uint16_t)buf[off + 2] << 8);
        if (sptr < 0x0100) continue;
        size_t stream_file_off = (size_t)(sptr - 0x0100);

        /* Standard stub with 16-byte banner: stream_ptr = reservoir + 4 + 16 */
        if (off + 23 <= len &&
            memcmp(buf + off + 3, "4kZIP(c)95pascal", 16) == 0 &&
            stream_file_off == off + 23) {
            return off + 19;
        }

        /* Lean stub without banner: stream_ptr = reservoir + 4 */
        if (stream_file_off == off + 7 && len >= off + 7) {
            return off + 3;
        }
    }
    return 0;
}

static void init_bitstream_from_input(const uint8_t *buf, size_t len) {
    size_t res_off = detect_4kzip_reservoir_offset(buf, len);
    if (res_off > 0 && res_off + 4 <= len) {
        bits_remaining = 8;
        bit_reservoir  = (uint32_t)buf[res_off + 0]
                       | ((uint32_t)buf[res_off + 1] << 8)
                       | ((uint32_t)buf[res_off + 2] << 16)
                       | ((uint32_t)buf[res_off + 3] << 24);
        stream_ptr     = buf + res_off + 4;
        stream_end     = buf + len;
        return;
    }

    /* Raw compressed stream fallback */
    stream_ptr     = buf;
    stream_end     = buf + len;
    bit_reservoir  = 0;

    for (int i = 0; i < 4 && stream_ptr < stream_end; i++) {
        bit_reservoir |= ((uint32_t)(*stream_ptr++)) << (i * 8);
    }
    bits_remaining = 8;
}

static uint16_t read_bits(uint8_t count) {
    if (count == 0) {
        return 0;
    }

    uint16_t mask   = (uint16_t)((1u << count) - 1u);
    uint16_t result = (uint16_t)(bit_reservoir & mask);

    bit_reservoir  >>= count;
    bits_remaining  -= count;

    while (bits_remaining <= 0) {
        uint8_t byte = (stream_ptr < stream_end) ? *stream_ptr++ : 0;
        bit_reservoir  |= ((uint32_t)byte) << (bits_remaining + 24);
        bits_remaining += 8;
    }

    return result;
}

/* ------------------------------------------------------------------------- */
/* Canonical Huffman Tree Builder (026A find_or_alloc_node + 0275 branch)    */
/* ------------------------------------------------------------------------- */

static uint16_t alloc_branch_node(
    uint16_t *tree_pool,
    uint16_t *next_free_word,
    uint8_t  *code_lengths,
    uint16_t  length,
    uint8_t   depth
);

static uint16_t find_or_alloc_node(
    uint16_t *tree_pool,
    uint16_t *next_free_word,
    uint8_t  *code_lengths,
    uint16_t  length,
    uint8_t   target_depth
) {
    if (target_depth > 16) {
        fprintf(stderr, "Error: Huffman tree depth exceeded 16 bits.\n");
        exit(1);
    }

    for (uint16_t i = 0; i < length; i++) {
        if (code_lengths[i] == target_depth) {
            code_lengths[i] = 0;
            return (uint16_t)(i | 0x8000u);
        }
    }

    return alloc_branch_node(tree_pool, next_free_word, code_lengths, length, target_depth);
}

static uint16_t alloc_branch_node(
    uint16_t *tree_pool,
    uint16_t *next_free_word,
    uint8_t  *code_lengths,
    uint16_t  length,
    uint8_t   depth
) {
    uint16_t node_word_idx = *next_free_word;
    *next_free_word += 2;

    uint8_t next_depth = (uint8_t)(depth + 1);
    tree_pool[node_word_idx + 0] = find_or_alloc_node(
        tree_pool, next_free_word, code_lengths, length, next_depth
    );
    tree_pool[node_word_idx + 1] = find_or_alloc_node(
        tree_pool, next_free_word, code_lengths, length, next_depth
    );

    return node_word_idx;
}

static void build_huffman_tree(uint16_t *tree_pool, uint8_t *code_lengths, uint16_t length) {
    uint16_t next_free_word = 0;
    alloc_branch_node(tree_pool, &next_free_word, code_lengths, length, 0);
}

/* ------------------------------------------------------------------------- */
/* Huffman Tree Walker (0297 decode_huffman_symbol)                          */
/* ------------------------------------------------------------------------- */

static uint16_t decode_huffman_symbol(const uint16_t *tree_nodes) {
    uint16_t node_idx = 0;

    while (1) {
        uint16_t bit = read_bits(1);
        node_idx = tree_nodes[node_idx + bit];

        if (node_idx & 0x8000u) {
            return (uint16_t)(node_idx & 0x7FFFu);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Main Decompressor (0100 start)                                            */
/* ------------------------------------------------------------------------- */

static int decompress_4kzip(size_t *out_len) {
    h.num_literal_codes = read_bits(5) + 257;
    h.num_dist_codes    = read_bits(5) + 1;

    if (h.num_literal_codes > 288 || h.num_dist_codes > 32) {
        fprintf(stderr, "Error: invalid HLIT=%u or HDIST=%u\n",
                h.num_literal_codes, h.num_dist_codes);
        return -1;
    }

    memset(h.code_lengths, 0, sizeof(h.code_lengths));
    for (int i = 0; i < 19; i++) {
        h.code_lengths[i] = (uint8_t)read_bits(3);
    }

    build_huffman_tree(h.main_tree, h.code_lengths, 19);

    uint8_t *dest = h.code_lengths;
    uint8_t *end  = dest + h.num_literal_codes + h.num_dist_codes;

    while (dest < end) {
        uint16_t symbol       = decode_huffman_symbol(h.main_tree);
        uint8_t  value        = (uint8_t)symbol;
        uint16_t repeat_count = 1;

        if (symbol == 16) {
            if (dest == h.code_lengths) {
                fprintf(stderr, "Error: RLE repeat-prev at index 0\n");
                return -1;
            }
            repeat_count = read_bits(2) + 3;
            value        = dest[-1];
        } else if (symbol == 17) {
            repeat_count = read_bits(3) + 3;
            value        = 0;
        } else if (symbol == 18) {
            repeat_count = read_bits(7) + 11;
            value        = 0;
        } else if (symbol > 18) {
            fprintf(stderr, "Error: invalid code-length symbol %u\n", symbol);
            return -1;
        }

        if (dest + repeat_count > end) {
            fprintf(stderr, "Error: code-length RLE overflow\n");
            return -1;
        }

        memset(dest, value, repeat_count);
        dest += repeat_count;
    }

    build_huffman_tree(h.main_tree, h.code_lengths, h.num_literal_codes);
    build_huffman_tree(
        h.dist_tree,
        h.code_lengths + h.num_literal_codes,
        h.num_dist_codes
    );

    uint8_t *out     = h.out_buffer;
    uint8_t *out_end = h.out_buffer + sizeof(h.out_buffer);

    while (1) {
        uint16_t symbol = decode_huffman_symbol(h.main_tree);

        if (symbol < 256) {
            if (out >= out_end) {
                fprintf(stderr, "Error: output buffer overflow on literal\n");
                return -1;
            }
            *out++ = (uint8_t)symbol;
            continue;
        }

        if (symbol == 256) {
            *out_len = (size_t)(out - h.out_buffer);
            return 0;
        }

        uint16_t length;
        if (symbol < 265) {
            length = symbol - 254;
        } else if (symbol == 285) {
            length = 258;
        } else if (symbol < 285) {
            uint8_t  extra_bits = (uint8_t)((symbol - 261) >> 2);
            uint16_t base       = (uint16_t)((((symbol - 1) & 3) + 4) << extra_bits);
            length = read_bits(extra_bits) + base + 3;
        } else {
            fprintf(stderr, "Error: invalid length symbol %u\n", symbol);
            return -1;
        }

        uint16_t dist_symbol = decode_huffman_symbol(h.dist_tree);
        uint16_t distance;
        if (dist_symbol < 4) {
            distance = dist_symbol;
        } else {
            uint8_t  extra_bits = (uint8_t)((dist_symbol >> 1) - 1);
            uint16_t base       = (uint16_t)(((dist_symbol & 1) + 2) << extra_bits);
            distance = read_bits(extra_bits) + base;
        }

        if (out + length > out_end) {
            fprintf(stderr, "Error: output buffer overflow on match\n");
            return -1;
        }

        uint8_t *match_src = out - distance - 1;
        if (match_src < h.out_buffer) {
            size_t zero_pad = (size_t)(h.out_buffer - match_src);
            if (zero_pad > length) {
                zero_pad = length;
            }
            memset(out, 0, zero_pad);
            out       += zero_pad;
            match_src += zero_pad;
            length    -= (uint16_t)zero_pad;
        }

        for (uint16_t i = 0; i < length; i++) {
            *out++ = *match_src++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Crash Handler & Main Harness                                              */
/* ------------------------------------------------------------------------- */

static void handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    void *addr_list[10];
    int   addr_len = backtrace(addr_list, 10);

    fprintf(stderr, "Error: signal %d at address %p\n", sig, info ? info->si_addr : NULL);
    backtrace_symbols_fd(addr_list, addr_len, STDERR_FILENO);
    exit(EXIT_FAILURE);
}

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags     = SA_SIGINFO;
    sa.sa_sigaction = handler;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGSEGV, &sa, NULL) == -1) perror("sigaction(SIGSEGV)");
    if (sigaction(SIGBUS,  &sa, NULL) == -1) perror("sigaction(SIGBUS)");

    input_len = fread(in_buffer, 1, sizeof(in_buffer), stdin);
    if (input_len == 0) {
        fprintf(stderr, "Error: empty input stream.\n");
        return 1;
    }

    init_bitstream_from_input(in_buffer, input_len);

    size_t out_len = 0;
    if (decompress_4kzip(&out_len) == 0) {
        fwrite(h.out_buffer, 1, out_len, stdout);
        return 0;
    }

    fprintf(stderr, "Decompression failed.\n");
    return 1;
}
