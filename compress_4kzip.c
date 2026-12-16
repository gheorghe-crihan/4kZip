#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* 4kZIP (c) 95 pascal — High-Ratio Hash-Chain + Optimal DP Compressor       */
/* ------------------------------------------------------------------------- */

#define MAX_INPUT_SIZE   65280
#define WINDOW_SIZE      32768
#define WINDOW_MASK      (WINDOW_SIZE - 1)
#define HASH_BITS        15
#define HASH_SIZE        (1 << HASH_BITS)
#define HASH_MASK        (HASH_SIZE - 1)
#define MAX_CHAIN_LEN    4096
#define MAX_MATCH_LEN    258
#define MIN_MATCH_LEN    3
#define MAX_CODE_BITS    15
#define NUM_LIT_CODES    286
#define NUM_DIST_CODES   30
#define NUM_CL_CODES     19
#define INF_COST         0x3FFFFFFFu

/* ------------------------------------------------------------------------- */
/* LSB-first Bit Writer                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   byte_pos;
    uint32_t bit_buf;
    int      bit_count;
} BitWriter;

static void bw_init(BitWriter *bw, uint8_t *buf, size_t cap) {
    bw->buf       = buf;
    bw->cap       = cap;
    bw->byte_pos  = 0;
    bw->bit_buf   = 0;
    bw->bit_count = 0;
}

static int bw_put_bits(BitWriter *bw, uint32_t val, int count) {
    if (count == 0) return 0;
    bw->bit_buf   |= (val & ((1u << count) - 1u)) << bw->bit_count;
    bw->bit_count += count;

    while (bw->bit_count >= 8) {
        if (bw->byte_pos >= bw->cap) return -1;
        bw->buf[bw->byte_pos++] = (uint8_t)(bw->bit_buf & 0xFFu);
        bw->bit_buf   >>= 8;
        bw->bit_count  -= 8;
    }
    return 0;
}

static int bw_put_huff(BitWriter *bw, uint16_t code, uint8_t len) {
    for (int i = len - 1; i >= 0; i--) {
        if (bw_put_bits(bw, (code >> i) & 1u, 1) != 0) return -1;
    }
    return 0;
}

static int bw_flush(BitWriter *bw) {
    if (bw->bit_count > 0) {
        if (bw->byte_pos >= bw->cap) return -1;
        bw->buf[bw->byte_pos++] = (uint8_t)(bw->bit_buf & 0xFFu);
        bw->bit_buf   = 0;
        bw->bit_count = 0;
    }
    while (bw->byte_pos < 4) {
        if (bw->byte_pos >= bw->cap) return -1;
        bw->buf[bw->byte_pos++] = 0;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Length-Limited Canonical Huffman Tree Builder                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    int      sym;
    uint32_t freq;
} SymFreq;

static int cmp_sym_freq(const void *a, const void *b) {
    const SymFreq *sa = (const SymFreq *)a;
    const SymFreq *sb = (const SymFreq *)b;
    if (sa->freq != sb->freq) return (sa->freq > sb->freq) ? -1 : 1;
    return (sa->sym < sb->sym) ? -1 : 1;
}

static void compute_code_lengths(
    const uint32_t *freqs,
    int             num_syms,
    int             max_bits,
    uint8_t        *out_lens
) {
    memset(out_lens, 0, (size_t)num_syms);

    SymFreq active[320];
    int n = 0;
    for (int i = 0; i < num_syms; i++) {
        if (freqs[i] > 0) {
            active[n].sym  = i;
            active[n].freq = freqs[i];
            n++;
        }
    }

    if (n == 0) {
        out_lens[0] = 1;
        if (num_syms > 1) out_lens[1] = 1;
        return;
    }

    if (n == 1) {
        int only  = active[0].sym;
        int dummy = (only == 0) ? 1 : 0;
        out_lens[only]  = 1;
        out_lens[dummy] = 1;
        return;
    }

    qsort(active, (size_t)n, sizeof(SymFreq), cmp_sym_freq);

    int      parent[640];
    uint64_t weight[640];
    int      heap[320];
    int      heap_size = 0;

    memset(parent, -1, sizeof(parent));

    for (int i = 0; i < n; i++) {
        weight[i] = active[i].freq;
        heap[heap_size++] = i;
    }

    int next_node = n;
    while (heap_size > 1) {
        int min1 = 0;
        for (int i = 1; i < heap_size; i++) {
            if (weight[heap[i]] < weight[heap[min1]]) min1 = i;
        }
        int node1 = heap[min1];
        heap[min1] = heap[--heap_size];

        int min2 = 0;
        for (int i = 1; i < heap_size; i++) {
            if (weight[heap[i]] < weight[heap[min2]]) min2 = i;
        }
        int node2 = heap[min2];

        parent[node1]     = next_node;
        parent[node2]     = next_node;
        weight[next_node] = weight[node1] + weight[node2];
        heap[min2]        = next_node;
        next_node++;
    }

    int overflow = 0;
    uint8_t sym_lens[320];
    for (int i = 0; i < n; i++) {
        int d   = 0;
        int cur = i;
        while (parent[cur] != -1) {
            d++;
            cur = parent[cur];
        }
        if (d > max_bits) {
            d = max_bits;
            overflow = 1;
        }
        sym_lens[i] = (uint8_t)d;
    }

    if (overflow) {
        uint32_t max_kraft = 1u << max_bits;
        uint32_t kraft = 0;
        for (int i = 0; i < n; i++) {
            kraft += 1u << (max_bits - sym_lens[i]);
        }
        while (kraft > max_kraft) {
            for (int i = n - 1; i >= 0 && kraft > max_kraft; i--) {
                if (sym_lens[i] < max_bits) {
                    kraft -= 1u << (max_bits - sym_lens[i]);
                    sym_lens[i]++;
                    kraft += 1u << (max_bits - sym_lens[i]);
                }
            }
        }
        while (kraft < max_kraft) {
            for (int i = 0; i < n && kraft < max_kraft; i++) {
                if (sym_lens[i] > 1) {
                    uint32_t gain = 1u << (max_bits - sym_lens[i]);
                    if (kraft + gain <= max_kraft) {
                        sym_lens[i]--;
                        kraft += gain;
                    }
                }
            }
        }
    }

    for (int i = 0; i < n; i++) {
        out_lens[active[i].sym] = sym_lens[i];
    }
}

static void build_canonical_codes(
    const uint8_t *lens,
    int            num_syms,
    uint16_t      *out_codes
) {
    uint16_t bl_count[MAX_CODE_BITS + 1]  = {0};
    uint16_t next_code[MAX_CODE_BITS + 1] = {0};

    for (int i = 0; i < num_syms; i++) {
        if (lens[i] > 0) bl_count[lens[i]]++;
    }

    uint16_t code = 0;
    for (int bits = 1; bits <= MAX_CODE_BITS; bits++) {
        code = (uint16_t)((code + bl_count[bits - 1]) << 1);
        next_code[bits] = code;
    }

    memset(out_codes, 0, (size_t)num_syms * sizeof(uint16_t));
    for (int i = 0; i < num_syms; i++) {
        uint8_t l = lens[i];
        if (l > 0) {
            out_codes[i] = next_code[l]++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* DEFLATE Length / Distance Lookup Tables                                   */
/* ------------------------------------------------------------------------- */

static uint16_t len_sym_lut[MAX_MATCH_LEN + 1];
static uint16_t len_extra_lut[MAX_MATCH_LEN + 1];
static uint8_t  len_ebits_lut[MAX_MATCH_LEN + 1];

static uint16_t dist_sym_lut[WINDOW_SIZE + 1];
static uint16_t dist_extra_lut[WINDOW_SIZE + 1];
static uint8_t  dist_ebits_lut[WINDOW_SIZE + 1];

static void init_lz_luts(void) {
    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_ebits[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const uint8_t dist_ebits[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (int l = MIN_MATCH_LEN; l <= MAX_MATCH_LEN; l++) {
        for (int i = 28; i >= 0; i--) {
            if (l >= len_base[i]) {
                len_sym_lut[l]   = (uint16_t)(257 + i);
                len_extra_lut[l] = (uint16_t)(l - len_base[i]);
                len_ebits_lut[l] = len_ebits[i];
                break;
            }
        }
    }

    for (int d = 1; d <= WINDOW_SIZE; d++) {
        for (int i = 29; i >= 0; i--) {
            if (d >= dist_base[i]) {
                dist_sym_lut[d]   = (uint16_t)i;
                dist_extra_lut[d] = (uint16_t)(d - dist_base[i]);
                dist_ebits_lut[d] = dist_ebits[i];
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Hash-Chain LZ77 Matcher (Pre-computes best distance for every length)     */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint16_t dist_for_len[MAX_MATCH_LEN + 1];
    uint16_t max_len;
} PosMatches;

static inline uint32_t hash3(const uint8_t *p) {
    return (((uint32_t)p[0] << 10) ^ ((uint32_t)p[1] << 5) ^ (uint32_t)p[2]) & HASH_MASK;
}

static void find_all_matches(const uint8_t *in, size_t in_len, PosMatches *pm) {
    int32_t *head = (int32_t *)malloc(HASH_SIZE * sizeof(int32_t));
    int32_t *prev = (int32_t *)malloc(in_len * sizeof(int32_t));
    if (!head || !prev) {
        fprintf(stderr, "Out of memory in hash-chain builder.\n");
        exit(1);
    }

    for (size_t i = 0; i < HASH_SIZE; i++) head[i] = -1;

    for (size_t pos = 0; pos < in_len; pos++) {
        memset(&pm[pos], 0, sizeof(PosMatches));

        size_t max_len = in_len - pos;
        if (max_len > MAX_MATCH_LEN) max_len = MAX_MATCH_LEN;

        /* 1. Virtual pre-buffer 0x00 run matching (unique to 4kZIP stub) */
        if (in[pos] == 0x00 && max_len >= MIN_MATCH_LEN) {
            size_t zlen = 0;
            while (zlen < max_len && in[pos + zlen] == 0x00) {
                zlen++;
            }
            for (size_t l = MIN_MATCH_LEN; l <= zlen; l++) {
                size_t vdist = pos + l;
                if (vdist <= WINDOW_SIZE) {
                    pm[pos].dist_for_len[l] = (uint16_t)vdist;
                    if (l > pm[pos].max_len) pm[pos].max_len = (uint16_t)l;
                }
            }
        }

        if (max_len < MIN_MATCH_LEN) continue;

        /* 2. Hash-chain search across sliding 32 KB window */
        uint32_t h = hash3(in + pos);
        int32_t  cand_pos = head[h];
        prev[pos] = cand_pos;
        head[h]   = (int32_t)pos;

        int chain_steps = 0;
        uint16_t cur_best = 0;

        while (cand_pos >= 0 && chain_steps < MAX_CHAIN_LEN) {
            size_t dist = pos - (size_t)cand_pos;
            if (dist > WINDOW_SIZE) break;

            if (in[cand_pos + cur_best] == in[pos + cur_best] &&
                in[cand_pos] == in[pos] &&
                in[cand_pos + 1] == in[pos + 1]) {

                size_t len = 2;
                while (len < max_len && in[cand_pos + len] == in[pos + len]) {
                    len++;
                }

                if (len >= MIN_MATCH_LEN) {
                    for (size_t l = (cur_best < MIN_MATCH_LEN ? MIN_MATCH_LEN : cur_best + 1); l <= len; l++) {
                        if (pm[pos].dist_for_len[l] == 0 || dist < pm[pos].dist_for_len[l]) {
                            pm[pos].dist_for_len[l] = (uint16_t)dist;
                        }
                    }
                    if (len > pm[pos].max_len) pm[pos].max_len = (uint16_t)len;
                    if (len > cur_best) cur_best = (uint16_t)len;
                    if (cur_best == max_len) break;
                }
            }

            cand_pos = prev[cand_pos];
            chain_steps++;
        }
    }

    free(head);
    free(prev);
}

/* ------------------------------------------------------------------------- */
/* Tokenization: Pass 1 (Lazy Match) & Pass 2+ (Optimal Viterbi DP)          */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint16_t lit_or_len;
    uint16_t len_extra;
    uint8_t  len_ebits;
    uint16_t dist_sym;
    uint16_t dist_extra;
    uint8_t  dist_ebits;
} LZToken;

static size_t emit_lazy_parse(
    const uint8_t    *in,
    size_t            in_len,
    const PosMatches *pm,
    LZToken          *tokens
) {
    size_t num_tokens = 0;
    size_t pos = 0;

    while (pos < in_len) {
        uint16_t len  = pm[pos].max_len;
        uint16_t dist = (len >= MIN_MATCH_LEN) ? pm[pos].dist_for_len[len] : 0;

        /* 1-step lazy evaluation: defer if pos+1 yields a longer match */
        if (len >= MIN_MATCH_LEN && pos + 1 < in_len) {
            uint16_t next_len = pm[pos + 1].max_len;
            if (next_len > len + 1) {
                len = 0;
            }
        }

        if (len >= MIN_MATCH_LEN) {
            LZToken *t = &tokens[num_tokens++];
            t->lit_or_len = len_sym_lut[len];
            t->len_extra  = len_extra_lut[len];
            t->len_ebits  = len_ebits_lut[len];
            t->dist_sym   = dist_sym_lut[dist];
            t->dist_extra = dist_extra_lut[dist];
            t->dist_ebits = dist_ebits_lut[dist];
            pos += len;
        } else {
            LZToken *t = &tokens[num_tokens++];
            memset(t, 0, sizeof(*t));
            t->lit_or_len = in[pos++];
        }
    }

    LZToken *eob = &tokens[num_tokens++];
    memset(eob, 0, sizeof(*eob));
    eob->lit_or_len = 256;
    return num_tokens;
}

static size_t emit_optimal_dp_parse(
    const uint8_t    *in,
    size_t            in_len,
    const PosMatches *pm,
    const uint8_t    *lit_lens,
    const uint8_t    *dist_lens,
    LZToken          *tokens
) {
    uint32_t *dp_cost   = (uint32_t *)malloc((in_len + 1) * sizeof(uint32_t));
    uint16_t *best_len  = (uint16_t *)calloc(in_len + 1, sizeof(uint16_t));
    uint16_t *best_dist = (uint16_t *)calloc(in_len + 1, sizeof(uint16_t));
    if (!dp_cost || !best_len || !best_dist) {
        fprintf(stderr, "Out of memory in DP parser.\n");
        exit(1);
    }

    for (size_t i = 0; i < in_len; i++) dp_cost[i] = INF_COST;
    dp_cost[in_len] = 0;

    /* Backward shortest-path DP using exact Huffman symbol + extra bit costs */
    for (size_t pos = in_len; pos > 0; ) {
        pos--;

        /* Option A: Emit literal byte */
        uint32_t lcost = lit_lens[in[pos]] ? lit_lens[in[pos]] : 15;
        if (dp_cost[pos + 1] + lcost < dp_cost[pos]) {
            dp_cost[pos]   = dp_cost[pos + 1] + lcost;
            best_len[pos]  = 1;
            best_dist[pos] = 0;
        }

        /* Option B: Try every available match length at pos */
        uint16_t mlen = pm[pos].max_len;
        for (uint16_t l = MIN_MATCH_LEN; l <= mlen; l++) {
            uint16_t d = pm[pos].dist_for_len[l];
            if (d == 0) continue;

            uint16_t lsym = len_sym_lut[l];
            uint16_t dsym = dist_sym_lut[d];

            uint32_t l_bits = lit_lens[lsym] ? lit_lens[lsym] : 15;
            uint32_t d_bits = dist_lens[dsym] ? dist_lens[dsym] : 15;
            uint32_t total_bits = l_bits + len_ebits_lut[l] + d_bits + dist_ebits_lut[d];

            if (dp_cost[pos + l] + total_bits < dp_cost[pos]) {
                dp_cost[pos]   = dp_cost[pos + l] + total_bits;
                best_len[pos]  = l;
                best_dist[pos] = d;
            }
        }
    }

    /* Reconstruct optimal token sequence forward */
    size_t num_tokens = 0;
    size_t pos = 0;
    while (pos < in_len) {
        uint16_t l = best_len[pos];
        uint16_t d = best_dist[pos];
        if (l >= MIN_MATCH_LEN) {
            LZToken *t = &tokens[num_tokens++];
            t->lit_or_len = len_sym_lut[l];
            t->len_extra  = len_extra_lut[l];
            t->len_ebits  = len_ebits_lut[l];
            t->dist_sym   = dist_sym_lut[d];
            t->dist_extra = dist_extra_lut[d];
            t->dist_ebits = dist_ebits_lut[d];
            pos += l;
        } else {
            LZToken *t = &tokens[num_tokens++];
            memset(t, 0, sizeof(*t));
            t->lit_or_len = in[pos++];
        }
    }

    LZToken *eob = &tokens[num_tokens++];
    memset(eob, 0, sizeof(*eob));
    eob->lit_or_len = 256;

    free(dp_cost);
    free(best_len);
    free(best_dist);
    return num_tokens;
}

/* ------------------------------------------------------------------------- */
/* RLE-Encode Combined Literal/Length + Distance Code-Length Table           */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t sym;
    uint8_t extra;
    uint8_t ebits;
} RLEItem;

static size_t rle_encode_lengths(const uint8_t *lens, int total_codes, RLEItem *out_rle) {
    size_t count = 0;
    int i = 0;

    while (i < total_codes) {
        uint8_t val = lens[i];
        int run = 1;
        while (i + run < total_codes && lens[i + run] == val) {
            run++;
        }

        if (val == 0) {
            while (run >= 11) {
                int chunk = (run > 138) ? 138 : run;
                out_rle[count++] = (RLEItem){ 18, (uint8_t)(chunk - 11), 7 };
                run -= chunk;
                i   += chunk;
            }
            while (run >= 3) {
                int chunk = (run > 10) ? 10 : run;
                out_rle[count++] = (RLEItem){ 17, (uint8_t)(chunk - 3), 3 };
                run -= chunk;
                i   += chunk;
            }
            while (run > 0) {
                out_rle[count++] = (RLEItem){ 0, 0, 0 };
                run--;
                i++;
            }
        } else {
            out_rle[count++] = (RLEItem){ val, 0, 0 };
            run--;
            i++;
            while (run >= 3) {
                int chunk = (run > 6) ? 6 : run;
                out_rle[count++] = (RLEItem){ 16, (uint8_t)(chunk - 3), 2 };
                run -= chunk;
                i   += chunk;
            }
            while (run > 0) {
                out_rle[count++] = (RLEItem){ val, 0, 0 };
                run--;
                i++;
            }
        }
    }

    return count;
}

/* ------------------------------------------------------------------------- */
/* Serialize Token Stream into 4kZIP Bitstream                               */
/* ------------------------------------------------------------------------- */

static int serialize_tokens(
    const LZToken *tokens,
    size_t         num_tokens,
    uint8_t       *out,
    size_t         out_cap,
    size_t        *out_len,
    uint8_t        out_lit_lens[NUM_LIT_CODES],
    uint8_t        out_dist_lens[NUM_DIST_CODES]
) {
    uint32_t lit_freqs[NUM_LIT_CODES]   = {0};
    uint32_t dist_freqs[NUM_DIST_CODES] = {0};

    for (size_t i = 0; i < num_tokens; i++) {
        lit_freqs[tokens[i].lit_or_len]++;
        if (tokens[i].lit_or_len > 256) {
            dist_freqs[tokens[i].dist_sym]++;
        }
    }

    int hlit = NUM_LIT_CODES;
    while (hlit > 257 && lit_freqs[hlit - 1] == 0) hlit--;

    /* Always keep hdist >= 2 so Kraft sum == 1.0 in 4kZIP's recursive DFS builder */
    int hdist = NUM_DIST_CODES;
    while (hdist > 2 && dist_freqs[hdist - 1] == 0) hdist--;

    uint8_t  lit_lens[NUM_LIT_CODES];
    uint16_t lit_codes[NUM_LIT_CODES];
    compute_code_lengths(lit_freqs, hlit, MAX_CODE_BITS, lit_lens);
    build_canonical_codes(lit_lens, hlit, lit_codes);

    uint8_t  dist_lens[NUM_DIST_CODES];
    uint16_t dist_codes[NUM_DIST_CODES];
    compute_code_lengths(dist_freqs, hdist, MAX_CODE_BITS, dist_lens);
    build_canonical_codes(dist_lens, hdist, dist_codes);

    if (out_lit_lens)  memcpy(out_lit_lens, lit_lens, NUM_LIT_CODES);
    if (out_dist_lens) memcpy(out_dist_lens, dist_lens, NUM_DIST_CODES);

    uint8_t combined_lens[NUM_LIT_CODES + NUM_DIST_CODES];
    memcpy(combined_lens, lit_lens, (size_t)hlit);
    memcpy(combined_lens + hlit, dist_lens, (size_t)hdist);

    RLEItem rle_items[NUM_LIT_CODES + NUM_DIST_CODES];
    size_t  num_rle = rle_encode_lengths(combined_lens, hlit + hdist, rle_items);

    uint32_t cl_freqs[NUM_CL_CODES] = {0};
    for (size_t i = 0; i < num_rle; i++) {
        cl_freqs[rle_items[i].sym]++;
    }

    uint8_t  cl_lens[NUM_CL_CODES];
    uint16_t cl_codes[NUM_CL_CODES];
    compute_code_lengths(cl_freqs, NUM_CL_CODES, 7, cl_lens);
    build_canonical_codes(cl_lens, NUM_CL_CODES, cl_codes);

    BitWriter bw;
    bw_init(&bw, out, out_cap);

    if (bw_put_bits(&bw, (uint32_t)(hlit - 257), 5) != 0) return -1;
    if (bw_put_bits(&bw, (uint32_t)(hdist - 1), 5) != 0) return -1;

    for (int i = 0; i < NUM_CL_CODES; i++) {
        if (bw_put_bits(&bw, cl_lens[i], 3) != 0) return -1;
    }

    for (size_t i = 0; i < num_rle; i++) {
        uint8_t sym = rle_items[i].sym;
        if (bw_put_huff(&bw, cl_codes[sym], cl_lens[sym]) != 0) return -1;
        if (rle_items[i].ebits > 0) {
            if (bw_put_bits(&bw, rle_items[i].extra, rle_items[i].ebits) != 0) return -1;
        }
    }

    for (size_t i = 0; i < num_tokens; i++) {
        uint16_t sym = tokens[i].lit_or_len;
        if (bw_put_huff(&bw, lit_codes[sym], lit_lens[sym]) != 0) return -1;

        if (sym > 256) {
            if (tokens[i].len_ebits > 0) {
                if (bw_put_bits(&bw, tokens[i].len_extra, tokens[i].len_ebits) != 0) return -1;
            }
            uint16_t dsym = tokens[i].dist_sym;
            if (bw_put_huff(&bw, dist_codes[dsym], dist_lens[dsym]) != 0) return -1;
            if (tokens[i].dist_ebits > 0) {
                if (bw_put_bits(&bw, tokens[i].dist_extra, tokens[i].dist_ebits) != 0) return -1;
            }
        }
    }

    if (bw_flush(&bw) != 0) return -1;
    *out_len = bw.byte_pos;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Multi-Pass Optimal 4kZIP Compressor                                       */
/* ------------------------------------------------------------------------- */

static int compress_4kzip_optimal(
    const uint8_t *in,
    size_t         in_len,
    uint8_t       *out,
    size_t         out_cap,
    size_t        *out_len
) {
    init_lz_luts();

    PosMatches *pm       = (PosMatches *)malloc(in_len * sizeof(PosMatches));
    LZToken    *tokens   = (LZToken *)malloc((in_len + 2) * sizeof(LZToken));
    uint8_t    *cand_buf = (uint8_t *)malloc(out_cap);
    if (!pm || !tokens || !cand_buf) {
        free(pm); free(tokens); free(cand_buf);
        return -1;
    }

    find_all_matches(in, in_len, pm);

    uint8_t lit_lens[NUM_LIT_CODES];
    uint8_t dist_lens[NUM_DIST_CODES];

    /* Pass 1: Lazy LZ77 parse */
    size_t num_tokens = emit_lazy_parse(in, in_len, pm, tokens);
    size_t best_size  = 0;
    if (serialize_tokens(tokens, num_tokens, out, out_cap, &best_size, lit_lens, dist_lens) != 0) {
        free(pm); free(tokens); free(cand_buf);
        return -1;
    }

    /* Passes 2..5: Iterative Zopfli-style Viterbi DP cost refinement */
    for (int iter = 0; iter < 4; iter++) {
        num_tokens = emit_optimal_dp_parse(in, in_len, pm, lit_lens, dist_lens, tokens);
        size_t cand_size = 0;
        if (serialize_tokens(tokens, num_tokens, cand_buf, out_cap, &cand_size, lit_lens, dist_lens) != 0) {
            break;
        }
        if (cand_size < best_size) {
            best_size = cand_size;
            memcpy(out, cand_buf, cand_size);
        } else if (cand_size == best_size) {
            break;
        }
    }

    *out_len = best_size;
    free(pm);
    free(tokens);
    free(cand_buf);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Dynamic Stub Detection & Patching                                         */
/* ------------------------------------------------------------------------- */

/*
 * Scans a stub binary (either a standalone assembled 4kzip_stub*.com or a
 * previously packed .COM file like DIGI.COM) for the stub tail signature:
 *   [bits_remaining = 0x08] [stream_ptr_lo] [stream_ptr_hi] [optional "4kZIP(c)95pascal"]
 * Returns the file offset of `bit_reservoir` (where compressed data begins),
 * or 0 on failure.
 */
static size_t detect_stub_reservoir_offset(
    const uint8_t *buf,
    size_t         len,
    size_t        *out_state_off,
    int           *out_has_banner
) {
    size_t scan_limit = (len < 1024) ? len : 1024;
    for (size_t off = 0x0150; off + 3 <= scan_limit; off++) {
        if (buf[off] != 0x08) continue;

        uint16_t sptr = (uint16_t)buf[off + 1] | ((uint16_t)buf[off + 2] << 8);
        if (sptr < 0x0100) continue;
        size_t stream_file_off = (size_t)(sptr - 0x0100);

        /* Standard stub with 16-byte banner: stream_ptr = reservoir + 4 + 16 */
        if (off + 19 <= scan_limit &&
            memcmp(buf + off + 3, "4kZIP(c)95pascal", 16) == 0 &&
            stream_file_off == off + 23) {
            *out_state_off  = off;
            *out_has_banner = 1;
            return off + 19;
        }

        /* Lean stub without banner: stream_ptr = reservoir + 4 */
        if (stream_file_off == off + 7 && len >= off + 3) {
            *out_state_off  = off;
            *out_has_banner = 0;
            return off + 3;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CLI Entrypoint                                                            */
/* ------------------------------------------------------------------------- */

int main(int argc, char *argv[]) {
    const char *stub_path = NULL;
    int lean_mode = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--stub") == 0 && i + 1 < argc) {
            stub_path = argv[++i];
        } else if (strcmp(argv[i], "--lean") == 0) {
            lean_mode = 1;
        } else {
            fprintf(stderr, "Usage: %s [--stub template_4kzip.com] [--lean] < input > output\n", argv[0]);
            return 1;
        }
    }

    if (lean_mode && stub_path == NULL) {
        fprintf(stderr, "Error: --lean requires --stub <template_4kzip.com>.\n");
        return 1;
    }

    static uint8_t in_buf[MAX_INPUT_SIZE];
    static uint8_t comp_buf[MAX_INPUT_SIZE + 4096];

    size_t in_len = fread(in_buf, 1, sizeof(in_buf), stdin);
    if (in_len == 0) {
        fprintf(stderr, "Error: empty input.\n");
        return 1;
    }

    size_t comp_len = 0;
    if (compress_4kzip_optimal(in_buf, in_len, comp_buf, sizeof(comp_buf), &comp_len) != 0) {
        fprintf(stderr, "Compression failed.\n");
        return 1;
    }

    if (stub_path != NULL) {
        FILE *f = fopen(stub_path, "rb");
        if (!f) {
            perror("fopen(--stub)");
            return 1;
        }
        uint8_t stub[2048];
        size_t stub_read = fread(stub, 1, sizeof(stub), f);
        fclose(f);

        size_t state_off  = 0;
        int    has_banner = 0;
        size_t res_off    = detect_stub_reservoir_offset(stub, stub_read, &state_off, &has_banner);

        if (res_off == 0) {
            fprintf(stderr, "Error: could not locate 4kZIP stub header in %s\n", stub_path);
            return 1;
        }

        if (!has_banner) {
            /* Stub was already assembled with -DLEAN */
            lean_mode = 1;
        }

        stub[state_off] = 0x08;
        if (lean_mode && has_banner) {
            /*
             * Strip the 16-byte banner at state_off+3..state_off+18, update stream_ptr
             * from (0x0100 + res_off + 4) to (0x0100 + state_off + 7), and relocate all
             * hardcoded 16-bit memory operands pointing to `bit_reservoir` (0x0100 + res_off)
             * inside `read_bits` (0x0120..state_off) by -16 bytes.
             */
            uint16_t old_res_addr = (uint16_t)(0x0100 + res_off);
            uint16_t new_res_addr = (uint16_t)(0x0100 + state_off + 3);
            uint16_t new_sptr     = (uint16_t)(new_res_addr + 4);

            stub[state_off + 1] = (uint8_t)(new_sptr & 0xFFu);
            stub[state_off + 2] = (uint8_t)((new_sptr >> 8) & 0xFFu);

            uint8_t old_lo = (uint8_t)(old_res_addr & 0xFFu);
            uint8_t old_hi = (uint8_t)((old_res_addr >> 8) & 0xFFu);
            uint8_t new_lo = (uint8_t)(new_res_addr & 0xFFu);
            uint8_t new_hi = (uint8_t)((new_res_addr >> 8) & 0xFFu);

            for (size_t i = 0x0120; i + 1 < state_off; i++) {
                if (stub[i] == old_lo && stub[i + 1] == old_hi) {
                    stub[i]     = new_lo;
                    stub[i + 1] = new_hi;
                }
            }

            size_t final_stub_len = state_off + 3;
            fwrite(stub, 1, final_stub_len, stdout);
            fwrite(comp_buf, 1, comp_len, stdout);
            fprintf(stderr, "Packed %zu -> %zu bytes (lean self-extracting .COM, %.2f%%)\n",
                    in_len, final_stub_len + comp_len,
                    100.0 * (double)(final_stub_len + comp_len) / (double)in_len);
        } else {
            uint16_t sptr = (uint16_t)(0x0100 + res_off + 4);
            stub[state_off + 1] = (uint8_t)(sptr & 0xFFu);
            stub[state_off + 2] = (uint8_t)((sptr >> 8) & 0xFFu);

            fwrite(stub, 1, res_off, stdout);
            fwrite(comp_buf, 1, comp_len, stdout);
            fprintf(stderr, "Packed %zu -> %zu bytes (%sself-extracting .COM, %.2f%%)\n",
                    in_len, res_off + comp_len,
                    lean_mode ? "lean " : "",
                    100.0 * (double)(res_off + comp_len) / (double)in_len);
        }
    } else {
        fwrite(comp_buf, 1, comp_len, stdout);
        fprintf(stderr, "Compressed %zu -> %zu bytes (raw stream, %.2f%%)\n",
                in_len, comp_len, 100.0 * (double)comp_len / (double)in_len);
    }

    return 0;
}
