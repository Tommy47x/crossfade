#pragma once

#include "align_types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace align
{

struct CacheKeyInput
{
    std::string track_id;
    std::string audio_fingerprint;
    std::string lyrics_text;
    bool anchor_aware = false;
    bool no_vocal_sep = true;
    std::string vocal_model_id = "none";
    std::string align_model_id;
    std::string vocab_hash;
    int schema_version = kCacheSchemaVersion;
    // Schema v2: optional karaoke stage and diarization must invalidate cache.
    std::string karaoke_model_id = "none";
    bool diarization_enabled = false;
    std::string seg_model_id = "none";
    std::string embed_model_id = "none";
    int num_speakers = 0;
};

std::string hash_hex(const std::string &data);
std::string audio_fingerprint(const std::string &audio_path);
std::string model_id(const std::string &model_path);
std::string make_cache_key(const CacheKeyInput &in);

std::string default_align_cache_dir();
std::string default_models_dir();
std::string alignment_cache_path(const std::string &cache_dir, const std::string &key);
std::string alignment_sidecar_path(const std::string &lrc_path);
std::string vocal_stem_path(const std::string &cache_dir, const std::string &stem_key);
std::string lead_stem_path(const std::string &cache_dir, const std::string &stem_key);
std::string backing_stem_path(const std::string &cache_dir, const std::string &stem_key);
std::string make_stem_cache_key(const std::string &audio_fp,
                                const std::string &vocal_model_id,
                                const std::string &karaoke_model_id = "none",
                                int schema_version = kCacheSchemaVersion);

bool write_alignment_result(const std::string &lrc_path, const std::string &cache_key,
                            const std::string &track_id, const std::string &lyrics_hash,
                            const std::string &vocal_model_id,
                            const std::string &align_model_id,
                            const std::string &source,
                            const std::string &source_provider,
                            const AlignmentResult &result,
                            std::string &error);
bool load_alignment_result(const std::string &lrc_path,
                           const std::string &expected_cache_key,
                           AlignmentResult &out, std::string &error);

bool write_vocal_stem(const std::string &path, const std::vector<float> &samples_16k,
                      const std::vector<float> &rms, int hop_samples,
                      std::string &error);
bool read_vocal_stem(const std::string &path, std::vector<float> &samples_16k,
                     std::vector<float> &rms, int &hop_samples, std::string &error);
bool prune_vocal_stem_cache(const std::string &cache_dir, int64_t max_bytes);
void clear_align_cache(const std::string &cache_dir, bool clear_stems, bool clear_alignments);
// Lightweight per-track sticky Revert preference, stored atomically in
// <cache_dir>/prefer_original.json. Revert sets true; Re-sync clears it.
bool is_prefer_original(const std::string &cache_dir, const std::string &track_id);
bool set_prefer_original(const std::string &cache_dir, const std::string &track_id,
                         bool value);

// Negative cache for automatic background sync failures, keyed by
// (audio_fingerprint, cache_key). Lyric edits / model / schema changes alter
// cache_key and therefore automatically miss old entries; manual Re-sync
// clears the matching entry.
bool negative_cache_contains(const std::string &cache_dir,
                             const std::string &audio_fp,
                             const std::string &cache_key);
bool negative_cache_set(const std::string &cache_dir, const std::string &audio_fp,
                        const std::string &cache_key, const std::string &error);
void negative_cache_clear(const std::string &cache_dir, const std::string &audio_fp,
                          const std::string &cache_key);
void negative_cache_clear_all(const std::string &cache_dir);
struct CacheUsage
{
    uint64_t alignment_bytes = 0;
    uint64_t stem_bytes = 0;
    uint64_t total_bytes() const { return alignment_bytes + stem_bytes; }
};
CacheUsage align_cache_usage(const std::string &cache_dir);
void cleanup_stale_tmp_files(const std::string &dir);

struct ModelFilesStatus
{
    std::string models_dir;
    std::string vocal_model;
    std::string vocal_meta;
    std::string align_model;
    std::string vocab;
    // Optional Stage 1b karaoke (lead/backing) model.
    std::string karaoke_model;
    std::string karaoke_meta;
    // Optional sherpa-onnx diarization models.
    std::string seg_model;
    std::string embed_model;
    bool vocal_ok = false;
    bool vocal_meta_ok = false;
    bool karaoke_ok = false;
    bool karaoke_meta_ok = false;
    bool seg_ok = false;
    bool embed_ok = false;
    bool align_ok = false;
    bool vocab_ok = false;
};
ModelFilesStatus detect_model_files(const std::string &models_dir);

} // namespace align
