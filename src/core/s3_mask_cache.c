#include "s3_mask_cache.h"
#include "s3_log.h"
#include "lz4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S3_MASK_INDEX_MAGIC 0x31494D53u /* "SMI1" */
#define S3_MASK_DATA_MAGIC  0x31444D53u /* "SMD1" */

typedef struct S3DiskSlot {
    uint64_t offset;
    uint32_t comp_size;
    uint32_t crc32;
} S3DiskSlot;

typedef struct S3LruNode {
    int32_t object_id;
    int64_t frame_idx;
    uint8_t *data;
    struct S3LruNode *prev;
    struct S3LruNode *next;
} S3LruNode;

typedef struct S3ObjectDiskStore {
    bool open;
    FILE *data_fp;
    FILE *idx_fp;
    S3DiskSlot *slots;
    uint32_t pending_writes;
    int64_t data_end_off;
} S3ObjectDiskStore;

struct S3MaskCache {
    char cache_dir[S3_MAX_PATH_UTF8];
    int32_t mask_w;
    int32_t mask_h;
    int64_t frame_count;
    size_t frame_bytes;
    size_t ram_budget;
    size_t ram_used;
    size_t evictions;
    S3Mutex lock;
    S3LruNode *head;
    S3LruNode *tail;
    char *comp_scratch;
    int comp_scratch_cap;
    S3ObjectDiskStore objects[S3_MAX_OBJECTS + 1]; /* 1-indexed */
};

static uint32_t g_crc32_table[256];
static volatile LONG g_crc32_init = 0;

static void init_crc32_table(void) {
    if (InterlockedCompareExchange(&g_crc32_init, 0, 0) == 2) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
        g_crc32_table[i] = c;
    }
    InterlockedExchange(&g_crc32_init, 2);
}

static uint32_t s3_crc32(const uint8_t *data, size_t len) {
    init_crc32_table();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = (crc >> 8) ^ g_crc32_table[(crc ^ data[i]) & 0xFFu];
    }
    return ~crc;
}

static FILE *s3_wfopen_utf8(const char *utf8_path, const wchar_t *mode) {
    wchar_t wpath[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(utf8_path, wpath, S3_MAX_PATH_UTF8) <= 0) return NULL;
    return _wfopen(wpath, mode);
}

static S3Result ensure_obj_store(S3MaskCache *mc, int32_t object_id) {
    if (object_id < 1 || object_id > S3_MAX_OBJECTS) return S3_ERR_INVALID_ARG;
    S3ObjectDiskStore *st = &mc->objects[object_id];
    if (st->open) return S3_OK;

    if (s3_mkdir_recursive(mc->cache_dir) != S3_OK) return S3_ERR_IO;

    char data_path[S3_MAX_PATH_UTF8];
    char idx_path[S3_MAX_PATH_UTF8];
    snprintf(data_path, sizeof(data_path), "%s\\masks_obj_%d.s3m", mc->cache_dir, object_id);
    snprintf(idx_path, sizeof(idx_path), "%s\\masks_obj_%d.s3i", mc->cache_dir, object_id);

    st->slots = (S3DiskSlot *)calloc((size_t)mc->frame_count, sizeof(S3DiskSlot));
    if (!st->slots) return S3_ERR_NOMEM;

    bool idx_exists = s3_file_exists(idx_path);
    st->idx_fp = s3_wfopen_utf8(idx_path, idx_exists ? L"r+b" : L"w+b");
    if (!st->idx_fp) {
        free(st->slots);
        st->slots = NULL;
        return S3_ERR_IO;
    }

    if (idx_exists) {
        uint32_t magic = 0;
        int32_t w = 0, h = 0;
        int64_t fc = 0;
        if (fread(&magic, 4, 1, st->idx_fp) == 1 &&
            fread(&w, 4, 1, st->idx_fp) == 1 &&
            fread(&h, 4, 1, st->idx_fp) == 1 &&
            fread(&fc, 8, 1, st->idx_fp) == 1 &&
            magic == S3_MASK_INDEX_MAGIC &&
            w == mc->mask_w && h == mc->mask_h && fc == mc->frame_count) {
            size_t got = fread(st->slots, sizeof(S3DiskSlot), (size_t)mc->frame_count, st->idx_fp);
            if (got != (size_t)mc->frame_count) {
                memset(st->slots, 0, (size_t)mc->frame_count * sizeof(S3DiskSlot));
            }
        } else {
            /* Dimensions changed — reset stale index */
            _fseeki64(st->idx_fp, 0, SEEK_SET);
            idx_exists = false;
        }
    }

    if (!idx_exists) {
        uint32_t magic = S3_MASK_INDEX_MAGIC;
        fwrite(&magic, 4, 1, st->idx_fp);
        fwrite(&mc->mask_w, 4, 1, st->idx_fp);
        fwrite(&mc->mask_h, 4, 1, st->idx_fp);
        fwrite(&mc->frame_count, 8, 1, st->idx_fp);
        fwrite(st->slots, sizeof(S3DiskSlot), (size_t)mc->frame_count, st->idx_fp);
        fflush(st->idx_fp);
        st->data_fp = s3_wfopen_utf8(data_path, L"w+b");
        if (st->data_fp) {
            uint32_t dmagic = S3_MASK_DATA_MAGIC;
            fwrite(&dmagic, 4, 1, st->data_fp);
            fflush(st->data_fp);
        }
    } else {
        bool data_exists = s3_file_exists(data_path);
        st->data_fp = s3_wfopen_utf8(data_path, data_exists ? L"r+b" : L"w+b");
        if (st->data_fp && !data_exists) {
            uint32_t dmagic = S3_MASK_DATA_MAGIC;
            fwrite(&dmagic, 4, 1, st->data_fp);
            fflush(st->data_fp);
        }
    }

    if (!st->data_fp) {
        fclose(st->idx_fp);
        st->idx_fp = NULL;
        free(st->slots);
        st->slots = NULL;
        return S3_ERR_IO;
    }

    setvbuf(st->data_fp, NULL, _IOFBF, 262144);
    _fseeki64(st->data_fp, 0, SEEK_END);
    st->data_end_off = _ftelli64(st->data_fp);
    st->pending_writes = 0;
    st->open = true;
    return S3_OK;
}

static void lru_detach(S3MaskCache *mc, S3LruNode *n) {
    if (n->prev) n->prev->next = n->next;
    else mc->head = n->next;
    if (n->next) n->next->prev = n->prev;
    else mc->tail = n->prev;
    n->prev = NULL;
    n->next = NULL;
}

static void lru_push_front(S3MaskCache *mc, S3LruNode *n) {
    n->prev = NULL;
    n->next = mc->head;
    if (mc->head) mc->head->prev = n;
    mc->head = n;
    if (!mc->tail) mc->tail = n;
}

static S3LruNode *lru_find(S3MaskCache *mc, int32_t object_id, int64_t frame_idx) {
    for (S3LruNode *n = mc->head; n; n = n->next) {
        if (n->object_id == object_id && n->frame_idx == frame_idx) return n;
    }
    return NULL;
}

static void lru_evict_if_needed(S3MaskCache *mc) {
    while (mc->ram_used > mc->ram_budget && mc->tail) {
        S3LruNode *victim = mc->tail;
        lru_detach(mc, victim);
        mc->ram_used -= mc->frame_bytes;
        mc->evictions++;
        free(victim->data);
        free(victim);
    }
}

static S3Result lru_insert_or_update(S3MaskCache *mc,
                                     int32_t object_id,
                                     int64_t frame_idx,
                                     const uint8_t *alpha_u8) {
    S3LruNode *existing = lru_find(mc, object_id, frame_idx);
    if (existing) {
        memcpy(existing->data, alpha_u8, mc->frame_bytes);
        lru_detach(mc, existing);
        lru_push_front(mc, existing);
        return S3_OK;
    }
    S3LruNode *n = (S3LruNode *)calloc(1, sizeof(S3LruNode));
    if (!n) return S3_ERR_NOMEM;
    n->data = (uint8_t *)malloc(mc->frame_bytes);
    if (!n->data) {
        free(n);
        return S3_ERR_NOMEM;
    }
    n->object_id = object_id;
    n->frame_idx = frame_idx;
    memcpy(n->data, alpha_u8, mc->frame_bytes);
    lru_push_front(mc, n);
    mc->ram_used += mc->frame_bytes;
    lru_evict_if_needed(mc);
    return S3_OK;
}

S3MaskCache *s3_mask_cache_create(const char *cache_dir,
                                  int32_t mask_w,
                                  int32_t mask_h,
                                  int64_t frame_count,
                                  size_t ram_budget_bytes) {
    if (!cache_dir || mask_w <= 0 || mask_h <= 0 || frame_count <= 0) return NULL;
    S3MaskCache *mc = (S3MaskCache *)calloc(1, sizeof(S3MaskCache));
    if (!mc) return NULL;
    snprintf(mc->cache_dir, sizeof(mc->cache_dir), "%s", cache_dir);
    mc->mask_w = mask_w;
    mc->mask_h = mask_h;
    mc->frame_count = frame_count;
    mc->frame_bytes = (size_t)mask_w * (size_t)mask_h;
    mc->ram_budget = ram_budget_bytes > 0 ? ram_budget_bytes : (256u * 1024u * 1024u);
    s3_mutex_init(&mc->lock);
    return mc;
}

void s3_mask_cache_destroy(S3MaskCache *mc) {
    if (!mc) return;
    s3_mutex_lock(&mc->lock);
    S3LruNode *cur = mc->head;
    while (cur) {
        S3LruNode *nxt = cur->next;
        free(cur->data);
        free(cur);
        cur = nxt;
    }
    for (int i = 1; i <= S3_MAX_OBJECTS; ++i) {
        S3ObjectDiskStore *st = &mc->objects[i];
        if (st->data_fp) { fflush(st->data_fp); fclose(st->data_fp); }
        if (st->idx_fp) { fflush(st->idx_fp); fclose(st->idx_fp); }
        free(st->slots);
    }
    free(mc->comp_scratch);
    s3_mutex_unlock(&mc->lock);
    s3_mutex_destroy(&mc->lock);
    free(mc);
}

S3Result s3_mask_cache_put(S3MaskCache *mc,
                           int32_t object_id,
                           int64_t frame_idx,
                           const uint8_t *alpha_u8) {
    if (!mc || !alpha_u8 || object_id < 1 || object_id > S3_MAX_OBJECTS) return S3_ERR_INVALID_ARG;
    if (frame_idx < 0 || frame_idx >= mc->frame_count) return S3_ERR_INVALID_ARG;

    s3_mutex_lock(&mc->lock);
    S3Result r = ensure_obj_store(mc, object_id);
    if (r != S3_OK) {
        s3_mutex_unlock(&mc->lock);
        return r;
    }

    int max_dst = LZ4_compressBound((int)mc->frame_bytes);
    if (!mc->comp_scratch || mc->comp_scratch_cap < max_dst) {
        char *nb = (char *)realloc(mc->comp_scratch, (size_t)max_dst);
        if (!nb) {
            s3_mutex_unlock(&mc->lock);
            return S3_ERR_NOMEM;
        }
        mc->comp_scratch = nb;
        mc->comp_scratch_cap = max_dst;
    }

    int comp_size = LZ4_compress_default((const char *)alpha_u8, mc->comp_scratch, (int)mc->frame_bytes, max_dst);
    if (comp_size <= 0) {
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_IO;
    }

    S3ObjectDiskStore *st = &mc->objects[object_id];
    if (st->data_end_off < 4) {
        _fseeki64(st->data_fp, 0, SEEK_END);
        st->data_end_off = _ftelli64(st->data_fp);
    } else {
        _fseeki64(st->data_fp, st->data_end_off, SEEK_SET);
    }
    int64_t off = st->data_end_off;
    if (off < 4 || fwrite(mc->comp_scratch, 1, (size_t)comp_size, st->data_fp) != (size_t)comp_size) {
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_IO;
    }
    st->data_end_off += comp_size;

    S3DiskSlot slot;
    slot.offset = (uint64_t)off;
    slot.comp_size = (uint32_t)comp_size;
    slot.crc32 = s3_crc32(alpha_u8, mc->frame_bytes);
    st->slots[frame_idx] = slot;

    int64_t idx_off = 20 + frame_idx * (int64_t)sizeof(S3DiskSlot);
    _fseeki64(st->idx_fp, idx_off, SEEK_SET);
    fwrite(&slot, sizeof(S3DiskSlot), 1, st->idx_fp);

    /* Flush periodically rather than synchronously on every frame */
    st->pending_writes++;
    if (st->pending_writes >= 16) {
        fflush(st->data_fp);
        fflush(st->idx_fp);
        st->pending_writes = 0;
    }

    r = lru_insert_or_update(mc, object_id, frame_idx, alpha_u8);
    s3_mutex_unlock(&mc->lock);
    return r;
}

S3Result s3_mask_cache_get(S3MaskCache *mc,
                           int32_t object_id,
                           int64_t frame_idx,
                           uint8_t *out_buf) {
    if (!mc || !out_buf || object_id < 1 || object_id > S3_MAX_OBJECTS) return S3_ERR_INVALID_ARG;
    if (frame_idx < 0 || frame_idx >= mc->frame_count) return S3_ERR_INVALID_ARG;

    s3_mutex_lock(&mc->lock);
    S3LruNode *hit = lru_find(mc, object_id, frame_idx);
    if (hit) {
        memcpy(out_buf, hit->data, mc->frame_bytes);
        lru_detach(mc, hit);
        lru_push_front(mc, hit);
        s3_mutex_unlock(&mc->lock);
        return S3_OK;
    }

    S3Result r = ensure_obj_store(mc, object_id);
    if (r != S3_OK) {
        s3_mutex_unlock(&mc->lock);
        return r;
    }

    S3ObjectDiskStore *st = &mc->objects[object_id];
    S3DiskSlot slot = st->slots[frame_idx];
    if (slot.offset == 0 || slot.comp_size == 0) {
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_NOT_FOUND;
    }

    if (st->pending_writes > 0) {
        fflush(st->data_fp);
        fflush(st->idx_fp);
        st->pending_writes = 0;
    }
    char *comp = (char *)malloc(slot.comp_size);
    if (!comp) {
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_NOMEM;
    }
    _fseeki64(st->data_fp, (int64_t)slot.offset, SEEK_SET);
    if (fread(comp, 1, slot.comp_size, st->data_fp) != slot.comp_size) {
        free(comp);
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_IO;
    }

    int dec_bytes = LZ4_decompress_safe(comp, (char *)out_buf, (int)slot.comp_size, (int)mc->frame_bytes);
    free(comp);
    if (dec_bytes != (int)mc->frame_bytes) {
        S3_LOGE("mask_cache", "LZ4 decompress mismatch obj=%d frame=%lld", object_id, (long long)frame_idx);
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_IO;
    }

    if (s3_crc32(out_buf, mc->frame_bytes) != slot.crc32) {
        S3_LOGE("mask_cache", "CRC32 mismatch obj=%d frame=%lld", object_id, (long long)frame_idx);
        s3_mutex_unlock(&mc->lock);
        return S3_ERR_IO;
    }

    lru_insert_or_update(mc, object_id, frame_idx, out_buf);
    s3_mutex_unlock(&mc->lock);
    return S3_OK;
}

S3Result s3_mask_cache_get_combined(S3MaskCache *mc,
                                    const int32_t *object_ids,
                                    size_t object_count,
                                    int64_t frame_idx,
                                    uint8_t *out_buf,
                                    bool *out_any_tracked) {
    if (!mc || !out_buf) return S3_ERR_INVALID_ARG;
    if (out_any_tracked) *out_any_tracked = false;
    memset(out_buf, 0, mc->frame_bytes);

    if (!object_ids || object_count == 0) return S3_OK;

    uint8_t *tmp = (uint8_t *)malloc(mc->frame_bytes);
    if (!tmp) return S3_ERR_NOMEM;

    bool any = false;
    for (size_t i = 0; i < object_count; ++i) {
        S3Result r = s3_mask_cache_get(mc, object_ids[i], frame_idx, tmp);
        if (r == S3_OK) {
            any = true;
            for (size_t p = 0; p < mc->frame_bytes; ++p) {
                if (tmp[p] > out_buf[p]) out_buf[p] = tmp[p];
            }
        }
    }
    free(tmp);
    if (out_any_tracked) *out_any_tracked = any;
    return S3_OK;
}

bool s3_mask_cache_has_frame(S3MaskCache *mc, int32_t object_id, int64_t frame_idx) {
    if (!mc || object_id < 1 || object_id > S3_MAX_OBJECTS) return false;
    if (frame_idx < 0 || frame_idx >= mc->frame_count) return false;

    s3_mutex_lock(&mc->lock);
    bool has = false;
    if (lru_find(mc, object_id, frame_idx) != NULL) {
        has = true;
    } else if (ensure_obj_store(mc, object_id) == S3_OK) {
        has = (mc->objects[object_id].slots[frame_idx].comp_size > 0);
    }
    s3_mutex_unlock(&mc->lock);
    return has;
}

S3Result s3_mask_cache_invalidate_range(S3MaskCache *mc,
                                        int32_t object_id,
                                        int64_t start_frame,
                                        int64_t end_frame_inclusive) {
    if (!mc || object_id < 1 || object_id > S3_MAX_OBJECTS) return S3_ERR_INVALID_ARG;
    if (start_frame < 0) start_frame = 0;
    if (end_frame_inclusive >= mc->frame_count || end_frame_inclusive < 0) {
        end_frame_inclusive = mc->frame_count - 1;
    }

    s3_mutex_lock(&mc->lock);
    S3LruNode *cur = mc->head;
    while (cur) {
        S3LruNode *nxt = cur->next;
        if (cur->object_id == object_id &&
            cur->frame_idx >= start_frame &&
            cur->frame_idx <= end_frame_inclusive) {
            lru_detach(mc, cur);
            mc->ram_used -= mc->frame_bytes;
            free(cur->data);
            free(cur);
        }
        cur = nxt;
    }

    if (ensure_obj_store(mc, object_id) == S3_OK) {
        S3ObjectDiskStore *st = &mc->objects[object_id];
        for (int64_t f = start_frame; f <= end_frame_inclusive; ++f) {
            memset(&st->slots[f], 0, sizeof(S3DiskSlot));
        }
        int64_t idx_off = 20 + start_frame * (int64_t)sizeof(S3DiskSlot);
        _fseeki64(st->idx_fp, idx_off, SEEK_SET);
        fwrite(&st->slots[start_frame], sizeof(S3DiskSlot),
               (size_t)(end_frame_inclusive - start_frame + 1), st->idx_fp);
        fflush(st->idx_fp);
    }
    s3_mutex_unlock(&mc->lock);
    return S3_OK;
}

int32_t s3_mask_cache_width(const S3MaskCache *mc) { return mc ? mc->mask_w : 0; }
int32_t s3_mask_cache_height(const S3MaskCache *mc) { return mc ? mc->mask_h : 0; }
int64_t s3_mask_cache_frame_count(const S3MaskCache *mc) { return mc ? mc->frame_count : 0; }
size_t s3_mask_cache_ram_used(const S3MaskCache *mc) { return mc ? mc->ram_used : 0; }
size_t s3_mask_cache_eviction_count(const S3MaskCache *mc) { return mc ? mc->evictions : 0; }
