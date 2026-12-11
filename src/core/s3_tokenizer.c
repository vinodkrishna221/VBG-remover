#include "s3_tokenizer.h"
#include "s3_log.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct S3StrIntSlot {
    char *key;
    uint64_t hash;
    int32_t value;
    bool occupied;
} S3StrIntSlot;

typedef struct S3HashMap {
    S3StrIntSlot *slots;
    size_t cap;
    size_t count;
} S3HashMap;

struct S3Tokenizer {
    S3HashMap vocab;
    S3HashMap merges;
    char byte_encoder[256][4];
    int64_t bos_id;
    int64_t eos_id;
    size_t vocab_count;
};

static uint64_t fnv1a_64(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static char *s3_strdup_len(const char *s, size_t len) {
    char *p = (char *)malloc(len + 1);
    if (!p) return NULL;
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static bool hashmap_init(S3HashMap *m, size_t initial_cap) {
    size_t cap = 16;
    while (cap < initial_cap) cap <<= 1;
    m->slots = (S3StrIntSlot *)calloc(cap, sizeof(S3StrIntSlot));
    if (!m->slots) return false;
    m->cap = cap;
    m->count = 0;
    return true;
}

static void hashmap_free(S3HashMap *m) {
    if (!m || !m->slots) return;
    for (size_t i = 0; i < m->cap; ++i) {
        if (m->slots[i].occupied) free(m->slots[i].key);
    }
    free(m->slots);
    m->slots = NULL;
    m->cap = 0;
    m->count = 0;
}

static bool hashmap_rehash(S3HashMap *m, size_t new_cap) {
    S3StrIntSlot *ns = (S3StrIntSlot *)calloc(new_cap, sizeof(S3StrIntSlot));
    if (!ns) return false;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; ++i) {
        if (!m->slots[i].occupied) continue;
        size_t idx = (size_t)(m->slots[i].hash & mask);
        while (ns[idx].occupied) idx = (idx + 1) & mask;
        ns[idx] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = new_cap;
    return true;
}

static bool hashmap_put(S3HashMap *m, const char *key, int32_t value) {
    if ((m->count + 1) * 10 >= m->cap * 7) {
        if (!hashmap_rehash(m, m->cap * 2)) return false;
    }
    size_t len = strlen(key);
    uint64_t h = fnv1a_64(key, len);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)(h & mask);
    while (m->slots[idx].occupied) {
        if (m->slots[idx].hash == h && strcmp(m->slots[idx].key, key) == 0) {
            m->slots[idx].value = value;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    m->slots[idx].key = s3_strdup_len(key, len);
    if (!m->slots[idx].key) return false;
    m->slots[idx].hash = h;
    m->slots[idx].value = value;
    m->slots[idx].occupied = true;
    m->count++;
    return true;
}

static bool hashmap_get(const S3HashMap *m, const char *key, int32_t *out_val) {
    if (!m || !m->slots || m->cap == 0) return false;
    size_t len = strlen(key);
    uint64_t h = fnv1a_64(key, len);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)(h & mask);
    while (m->slots[idx].occupied) {
        if (m->slots[idx].hash == h && strcmp(m->slots[idx].key, key) == 0) {
            *out_val = m->slots[idx].value;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static void encode_utf8_cp(uint32_t cp, char out[4]) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        out[1] = '\0';
    } else if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        out[2] = '\0';
    } else {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        out[3] = '\0';
    }
}

static void init_byte_encoder(S3Tokenizer *tok) {
    bool is_direct[256];
    memset(is_direct, 0, sizeof(is_direct));
    for (int b = 33; b <= 126; ++b) is_direct[b] = true;
    for (int b = 161; b <= 172; ++b) is_direct[b] = true;
    for (int b = 174; b <= 255; ++b) is_direct[b] = true;

    uint32_t extra = 0;
    for (int b = 0; b < 256; ++b) {
        uint32_t cp = is_direct[b] ? (uint32_t)b : (256u + extra++);
        encode_utf8_cp(cp, tok->byte_encoder[b]);
    }
}

S3Tokenizer *s3_tokenizer_load_from_memory(const char *json_text) {
    if (!json_text) return NULL;
    cJSON *root = cJSON_Parse(json_text);
    if (!root) return NULL;

    S3Tokenizer *tok = (S3Tokenizer *)calloc(1, sizeof(S3Tokenizer));
    if (!tok) {
        cJSON_Delete(root);
        return NULL;
    }
    init_byte_encoder(tok);
    tok->bos_id = 49406;
    tok->eos_id = 49407;

    cJSON *model = cJSON_GetObjectItemCaseSensitive(root, "model");
    cJSON *vocab = model ? cJSON_GetObjectItemCaseSensitive(model, "vocab") : NULL;
    cJSON *merges = model ? cJSON_GetObjectItemCaseSensitive(model, "merges") : NULL;
    if (!cJSON_IsObject(vocab)) {
        cJSON_Delete(root);
        free(tok);
        return NULL;
    }

    int vcount = cJSON_GetArraySize(vocab);
    int mcount = cJSON_IsArray(merges) ? cJSON_GetArraySize(merges) : 0;
    if (!hashmap_init(&tok->vocab, (size_t)(vcount * 2 + 64)) ||
        !hashmap_init(&tok->merges, (size_t)(mcount * 2 + 64))) {
        s3_tokenizer_destroy(tok);
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *item = NULL;
    cJSON_ArrayForEach(item, vocab) {
        if (item->string && cJSON_IsNumber(item)) {
            hashmap_put(&tok->vocab, item->string, (int32_t)item->valuedouble);
            tok->vocab_count++;
        }
    }

    int32_t rank = 0;
    cJSON_ArrayForEach(item, merges) {
        char pair_key[512];
        if (cJSON_IsString(item) && item->valuestring) {
            snprintf(pair_key, sizeof(pair_key), "%s", item->valuestring);
            hashmap_put(&tok->merges, pair_key, rank);
        } else if (cJSON_IsArray(item) && cJSON_GetArraySize(item) >= 2) {
            cJSON *a = cJSON_GetArrayItem(item, 0);
            cJSON *b = cJSON_GetArrayItem(item, 1);
            if (cJSON_IsString(a) && cJSON_IsString(b)) {
                snprintf(pair_key, sizeof(pair_key), "%s %s", a->valuestring, b->valuestring);
                hashmap_put(&tok->merges, pair_key, rank);
            }
        }
        rank++;
    }

    cJSON *added = cJSON_GetObjectItemCaseSensitive(root, "added_tokens");
    cJSON *at = NULL;
    cJSON_ArrayForEach(at, added) {
        cJSON *content = cJSON_GetObjectItemCaseSensitive(at, "content");
        cJSON *id = cJSON_GetObjectItemCaseSensitive(at, "id");
        if (cJSON_IsString(content) && cJSON_IsNumber(id)) {
            hashmap_put(&tok->vocab, content->valuestring, (int32_t)id->valuedouble);
            if (strcmp(content->valuestring, "<|startoftext|>") == 0) {
                tok->bos_id = (int64_t)id->valuedouble;
            } else if (strcmp(content->valuestring, "<|endoftext|>") == 0) {
                tok->eos_id = (int64_t)id->valuedouble;
            }
        }
    }

    /* Fallback lookup in vocab if not in added_tokens */
    int32_t tmp_id = 0;
    if (hashmap_get(&tok->vocab, "<|startoftext|>", &tmp_id)) tok->bos_id = tmp_id;
    if (hashmap_get(&tok->vocab, "<|endoftext|>", &tmp_id)) tok->eos_id = tmp_id;

    cJSON_Delete(root);
    return tok;
}

S3Tokenizer *s3_tokenizer_load(const char *tokenizer_json_path) {
    if (!tokenizer_json_path || !tokenizer_json_path[0]) return NULL;
    wchar_t wpath[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(tokenizer_json_path, wpath, S3_MAX_PATH_UTF8) <= 0) return NULL;
    FILE *fp = _wfopen(wpath, L"rb");
    if (!fp) return NULL;

    _fseeki64(fp, 0, SEEK_END);
    int64_t sz = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 64 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';

    S3Tokenizer *tok = s3_tokenizer_load_from_memory(buf);
    free(buf);
    return tok;
}

void s3_tokenizer_destroy(S3Tokenizer *tok) {
    if (!tok) return;
    hashmap_free(&tok->vocab);
    hashmap_free(&tok->merges);
    free(tok);
}

static bool is_ascii_letter(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_ascii_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static bool is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

static size_t next_clip_token_span(const char *s, size_t len, size_t pos, size_t *out_end) {
    while (pos < len && is_ascii_space((unsigned char)s[pos])) pos++;
    if (pos >= len) {
        *out_end = pos;
        return pos;
    }

    /* Check CLIP contractions: 's, 't, 're, 've, 'm, 'll, 'd */
    if (s[pos] == '\'' && pos + 1 < len) {
        char c1 = (char)tolower((unsigned char)s[pos + 1]);
        if (c1 == 's' || c1 == 't' || c1 == 'm' || c1 == 'd') {
            *out_end = pos + 2;
            return pos;
        }
        if (pos + 2 < len) {
            char c2 = (char)tolower((unsigned char)s[pos + 2]);
            if ((c1 == 'r' && c2 == 'e') ||
                (c1 == 'v' && c2 == 'e') ||
                (c1 == 'l' && c2 == 'l')) {
                *out_end = pos + 3;
                return pos;
            }
        }
    }

    unsigned char ch = (unsigned char)s[pos];
    if (is_ascii_letter(ch) || ch >= 0x80u) {
        size_t e = pos + 1;
        while (e < len) {
            unsigned char ce = (unsigned char)s[e];
            if (is_ascii_letter(ce) || ce >= 0x80u) e++;
            else break;
        }
        *out_end = e;
        return pos;
    }

    if (is_ascii_digit(ch)) {
        /* CLIP regex matches single digits [\p{N}] individually */
        *out_end = pos + 1;
        return pos;
    }

    /* Non-space punctuation run */
    size_t e = pos + 1;
    while (e < len) {
        unsigned char ce = (unsigned char)s[e];
        if (!is_ascii_space(ce) && !is_ascii_letter(ce) && !is_ascii_digit(ce) && ce < 0x80u) {
            if (ce == '\'') break;
            e++;
        } else {
            break;
        }
    }
    *out_end = e;
    return pos;
}

static size_t bpe_encode_word(const S3Tokenizer *tok,
                              const char *word,
                              size_t word_len,
                              int64_t *out_ids,
                              size_t cap) {
    if (word_len == 0 || cap == 0) return 0;

    /* Transform bytes via CLIP byte_encoder; last symbol gets </w> suffix */
    size_t sym_cap = word_len + 1;
    char **syms = (char **)calloc(sym_cap, sizeof(char *));
    if (!syms) return 0;

    size_t n = 0;
    for (size_t i = 0; i < word_len; ++i) {
        unsigned char b = (unsigned char)tolower((unsigned char)word[i]);
        const char *enc = tok->byte_encoder[b];
        char buf[16];
        if (i + 1 == word_len) {
            snprintf(buf, sizeof(buf), "%s</w>", enc);
        } else {
            snprintf(buf, sizeof(buf), "%s", enc);
        }
        syms[n++] = s3_strdup_len(buf, strlen(buf));
    }

    while (n > 1) {
        int32_t best_rank = 0x7FFFFFFF;
        size_t best_idx = (size_t)-1;
        for (size_t i = 0; i + 1 < n; ++i) {
            size_t l1 = strlen(syms[i]);
            size_t l2 = strlen(syms[i + 1]);
            char *pair = (char *)malloc(l1 + l2 + 2);
            if (!pair) continue;
            memcpy(pair, syms[i], l1);
            pair[l1] = ' ';
            memcpy(pair + l1 + 1, syms[i + 1], l2 + 1);
            int32_t rank = 0;
            if (hashmap_get(&tok->merges, pair, &rank) && rank < best_rank) {
                best_rank = rank;
                best_idx = i;
            }
            free(pair);
        }
        if (best_idx == (size_t)-1) break;

        /* Merge all occurrences of the winning pair or the leftmost best pair */
        const char *first = syms[best_idx];
        const char *second = syms[best_idx + 1];
        size_t fl = strlen(first);
        size_t sl = strlen(second);
        char *merged_ref = (char *)malloc(fl + sl + 1);
        if (!merged_ref) break;
        memcpy(merged_ref, first, fl);
        memcpy(merged_ref + fl, second, sl + 1);

        size_t out_n = 0;
        for (size_t i = 0; i < n; ) {
            if (i + 1 < n && strcmp(syms[i], first) == 0 && strcmp(syms[i + 1], second) == 0) {
                free(syms[i]);
                free(syms[i + 1]);
                syms[out_n++] = s3_strdup_len(merged_ref, fl + sl);
                i += 2;
            } else {
                syms[out_n++] = syms[i];
                i += 1;
            }
        }
        free(merged_ref);
        n = out_n;
    }

    size_t written = 0;
    for (size_t i = 0; i < n && written < cap; ++i) {
        int32_t id = 0;
        if (hashmap_get(&tok->vocab, syms[i], &id)) {
            out_ids[written++] = (int64_t)id;
        }
    }

    for (size_t i = 0; i < n; ++i) free(syms[i]);
    free(syms);
    return written;
}

size_t s3_tokenizer_encode(const S3Tokenizer *tok,
                           const char *text,
                           int64_t *out_input_ids,
                           int64_t *out_attention_mask,
                           size_t max_len) {
    if (!tok || !out_input_ids || !out_attention_mask || max_len < 2) return 0;

    for (size_t i = 0; i < max_len; ++i) {
        out_input_ids[i] = 0;
        out_attention_mask[i] = 0;
    }

    size_t count = 0;
    out_input_ids[count] = tok->bos_id;
    out_attention_mask[count] = 1;
    count++;

    if (text && text[0]) {
        size_t len = strlen(text);
        size_t pos = 0;
        while (pos < len && count + 1 < max_len) {
            size_t end = pos;
            size_t start = next_clip_token_span(text, len, pos, &end);
            if (start >= end) break;
            size_t rem = (max_len - 1) - count;
            size_t n = bpe_encode_word(tok, text + start, end - start, out_input_ids + count, rem);
            for (size_t k = 0; k < n; ++k) {
                out_attention_mask[count + k] = 1;
            }
            count += n;
            pos = end;
        }
    }

    if (count < max_len) {
        out_input_ids[count] = tok->eos_id;
        out_attention_mask[count] = 1;
        count++;
    } else {
        out_input_ids[max_len - 1] = tok->eos_id;
        out_attention_mask[max_len - 1] = 1;
        count = max_len;
    }

    return count;
}

int64_t s3_tokenizer_bos_id(const S3Tokenizer *tok) { return tok ? tok->bos_id : 49406; }
int64_t s3_tokenizer_eos_id(const S3Tokenizer *tok) { return tok ? tok->eos_id : 49407; }
size_t s3_tokenizer_vocab_size(const S3Tokenizer *tok) { return tok ? tok->vocab_count : 0; }
