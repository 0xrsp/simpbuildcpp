#pragma once
#include "cache/store_impl.h"

namespace sb {

enum StoreMode : u32 {
    SM_BLOBS = 1,
    SM_DEDUPE = 2,
    SM_LINK = 4,
    SM_SYMLINK = 8,
    SM_ZALL = 16,
    SM_ZIDLE = 32,
    SM_ZTEXT = 64,
};
u32 store_modes_parse(const char* s);

bool blob_put(Store* s, const Digest& result, const char* obj, Digest* digest, u64* size, u32* code);
bool blob_get(Store* s, const Digest& result, const Digest& want, u64 want_size, const char* dest, u32* code);
u64 blob_trim(Store* s, u64 target, u64 only_over);
void blob_convert(Store* s);
u64 blob_freeze(Store* s, u64 idle_ms, u64 budget_ms, u32* count);

bool text_pack(const char* data, u32 len, int level, Vec<char>* out);
bool text_is_packed(const char* data, u32 len);
char* text_unpack(const char* data, u32 len, u64 max, u32* out_len);

bool hash_handle(void* h, u64 size_hint, Digest* digest, u64* size, u32* code);
bool copy_to_temp(void* src, u64 size_hint, u32 clone_cluster, const char* target8, char* tmp8, void** keep_open,
                  Digest* digest, u64* size, u32* code);
bool parse_out_header(const char* data, u32 len, u64* size, Digest* d, u32* text_off);

}   // namespace sb
