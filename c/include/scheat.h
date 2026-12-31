/* Scheat - lossless compression that looks inside your files.
 * Copyright (c) 2026 Taiizor. Released under the MIT License. */
#ifndef SCHEAT_H
#define SCHEAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCHEAT_VERSION_MAJOR 1
#define SCHEAT_VERSION_MINOR 1
#define SCHEAT_VERSION_PATCH 0
#define SCHEAT_VERSION_STRING "1.1.0"

#if defined(SCHEAT_SHARED) && defined(_WIN32)
#ifdef SCHEAT_BUILD
#define SCHEAT_API __declspec(dllexport)
#else
#define SCHEAT_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#define SCHEAT_API __attribute__((visibility("default")))
#else
#define SCHEAT_API
#endif

typedef enum {
    SCHEAT_OK = 0,
    SCHEAT_ERROR_ARGUMENT = 1,     /* invalid parameter */
    SCHEAT_ERROR_MEMORY = 2,       /* allocation failed */
    SCHEAT_ERROR_DST_SIZE = 3,     /* output buffer too small */
    SCHEAT_ERROR_FORMAT = 4,       /* not a Scheat frame */
    SCHEAT_ERROR_VERSION = 5,      /* frame written by a newer, incompatible version */
    SCHEAT_ERROR_CORRUPT = 6,      /* damaged data */
    SCHEAT_ERROR_CHECKSUM = 7,     /* decoded, but the checksum does not match */
    SCHEAT_ERROR_TRUNCATED = 8,    /* input ends inside a frame */
    SCHEAT_ERROR_LIMIT = 9         /* a limit in scheat_dparams was exceeded */
} scheat_status;

#define SCHEAT_LEVEL_MIN 0
#define SCHEAT_LEVEL_MAX 9
#define SCHEAT_LEVEL_DEFAULT 5
#define SCHEAT_MAX_THREADS 64
/* Largest input of one frame. Bigger data is stored as several frames. */
#define SCHEAT_FRAME_MAX ((size_t)1 << 30)

/* Compression settings. Zero-initialise, or use scheat_params_init(). */
typedef struct {
    int level;                     /* 0 (store) .. 9 (smallest) */
    int threads;                   /* 0: one per CPU. Never changes the output */
    int no_recompress;             /* 1: do not look inside PDF, ZIP, PNG, JPEG, ... */
    size_t frame_size;             /* input bytes per frame, 0: chosen from the level */
} scheat_params;

typedef struct {
    int threads;                   /* 0: one per CPU */
    uint64_t max_output;           /* refuse to produce more bytes than this; 0: no limit */
    uint64_t max_memory;           /* refuse frames that need more memory and use fewer threads to stay near it; 0: no limit */
} scheat_dparams;

typedef struct {
    uint64_t content_size;         /* size of the original data */
    uint64_t frame_size;           /* size of the frame, header included */
    uint64_t memory;               /* memory to decode with one thread, without the compressed data and a few MiB */
    int level;                     /* level it was written with (informative) */
    int flags;                     /* SCHEAT_FLAG_* */
} scheat_info;

/* The content is a tar stream created from files or directories by the tool */
#define SCHEAT_FLAG_ARCHIVE 1

SCHEAT_API const char *scheat_version(void);
SCHEAT_API const char *scheat_strerror(int status);
SCHEAT_API void scheat_params_init(scheat_params *p, int level);

/* Input bytes per frame if scheat_params.frame_size is 0. */
SCHEAT_API size_t scheat_default_frame_size(int level);

/* Largest possible output of scheat_compress() for n input bytes. */
SCHEAT_API size_t scheat_compress_bound(size_t n);

/* Compress src into dst. *dst_len: capacity on entry, size on return.
 * params may be NULL for the default level. */
SCHEAT_API scheat_status scheat_compress(void *dst, size_t *dst_len, const void *src, size_t src_len,
                                         const scheat_params *params);

/* Decompress one or more concatenated frames. dparams may be NULL. */
SCHEAT_API scheat_status scheat_decompress(void *dst, size_t *dst_len, const void *src, size_t src_len,
                                           const scheat_dparams *dparams);

/* Same, but the library allocates the result; release it with scheat_free(). */
SCHEAT_API scheat_status scheat_compress_alloc(uint8_t **out, size_t *out_len, const void *src, size_t src_len,
                                               const scheat_params *params);
SCHEAT_API scheat_status scheat_decompress_alloc(uint8_t **out, size_t *out_len, const void *src, size_t src_len,
                                                 const scheat_dparams *dparams);
SCHEAT_API void scheat_free(void *p);

/* Read the header of the frame at src. SCHEAT_ERROR_TRUNCATED: supply more
 * bytes (SCHEAT_HEADER_MAX always suffice). */
#define SCHEAT_HEADER_MAX 32
SCHEAT_API scheat_status scheat_frame_info(scheat_info *info, const void *src, size_t src_len);

/* Compress exactly one frame (src_len <= SCHEAT_FRAME_MAX) with extra flags.
 * This is the building block for streaming: frames can simply be concatenated. */
SCHEAT_API scheat_status scheat_compress_frame(uint8_t **out, size_t *out_len, const void *src, size_t src_len,
                                               const scheat_params *params, int flags);

#ifdef __cplusplus
}
#endif
#endif
