#ifndef S3_TOKENIZER_H
#define S3_TOKENIZER_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3Tokenizer S3Tokenizer;

/* Load Hugging Face tokenizer.json (CLIP Byte-Level BPE) into open-addressing hash maps. */
S3Tokenizer *s3_tokenizer_load(const char *tokenizer_json_path);

/* Build an in-memory minimal tokenizer from JSON string (useful for unit tests). */
S3Tokenizer *s3_tokenizer_load_from_memory(const char *json_text);

void s3_tokenizer_destroy(S3Tokenizer *tok);

/* Encode UTF-8 text into fixed-length CLIP token arrays (max_len <= 77, default S3_MAX_TOKENS=32).
 * Pads unused positions with pad_id (49407 / eos_id) and sets attention_mask = 0 for padding.
 * Returns number of non-padding tokens written (including BOS and EOS). */
size_t s3_tokenizer_encode(const S3Tokenizer *tok,
                           const char *text,
                           int64_t *out_input_ids,
                           int64_t *out_attention_mask,
                           size_t max_len);

int64_t s3_tokenizer_bos_id(const S3Tokenizer *tok);
int64_t s3_tokenizer_eos_id(const S3Tokenizer *tok);
size_t s3_tokenizer_vocab_size(const S3Tokenizer *tok);

#ifdef __cplusplus
}
#endif

#endif /* S3_TOKENIZER_H */
