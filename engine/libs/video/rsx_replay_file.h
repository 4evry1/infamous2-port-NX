#ifndef RSX_REPLAY_FILE_H
#define RSX_REPLAY_FILE_H
#include "rsx_replay_capture.h"
#include <stdio.h>
#include <stdlib.h>

#define RSX_REPLAY_FILE_LIMIT (16u * 1024u * 1024u)
#define RSX_REPLAY_FILE_HEADER 32u
#define RSX_REPLAY_FILE_TRAILER 8u
#define RSX_REPLAY_FILE_RECORDS 4096u

typedef struct rsx_replay_file {
    size_t bytes;
    uint32_t records;
    int stopped;
    FILE* file;
    unsigned char record[RSX_REPLAY_FILE_HEADER + 2 * RSX_REPLAY_CAPTURE_BYTES +
                         RSX_REPLAY_FILE_TRAILER];
} rsx_replay_file;

static inline void rsx_replay_file_u32(unsigned char* out, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) out[i] = (unsigned char)(value >> (i * 8));
}

static inline uint32_t rsx_replay_file_checksum(const unsigned char* data, size_t size)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ data[i]) * 16777619u;
    return hash;
}

static inline int rsx_replay_file_store(rsx_replay_file* writer,
    const char* mode, const char* path, const rsx_replay_capture* capture)
{
    unsigned char* record = writer->record;
    if (!mode || strcmp(mode, "2") || !path || !*path || writer->stopped ||
        !capture->valid) return 0;
    if (!capture->stride ||
        capture->vertex_count > RSX_REPLAY_CAPTURE_BYTES / capture->stride ||
        capture->index_count > RSX_REPLAY_CAPTURE_BYTES / 4u ||
        capture->vertex_bytes != (size_t)capture->vertex_count * capture->stride ||
        capture->index_bytes != (size_t)capture->index_count * 4u) return 0;
    const size_t size = RSX_REPLAY_FILE_HEADER + capture->vertex_bytes +
                        capture->index_bytes + RSX_REPLAY_FILE_TRAILER;
    if (writer->records >= RSX_REPLAY_FILE_RECORDS ||
        size > RSX_REPLAY_FILE_LIMIT - writer->bytes) {
        writer->stopped = 1;
        if (writer->file) {
            if (fclose(writer->file)) fprintf(stderr, "[rsx-replay] payload close failed\n");
            writer->file = NULL;
        }
        return 0;
    }
    memcpy(record, "RXP1", 4);
    rsx_replay_file_u32(record + 4, (uint32_t)size);
    rsx_replay_file_u32(record + 8, writer->records);
    rsx_replay_file_u32(record + 12, capture->topology);
    rsx_replay_file_u32(record + 16, capture->vertex_count);
    rsx_replay_file_u32(record + 20, capture->stride);
    rsx_replay_file_u32(record + 24, capture->index_count);
    rsx_replay_file_u32(record + 28, 0);
    memcpy(record + RSX_REPLAY_FILE_HEADER, capture->vertices, capture->vertex_bytes);
    for (uint32_t i = 0; i < capture->index_count; ++i) {
        uint32_t index;
        memcpy(&index, capture->indices + i * 4u, 4);
        rsx_replay_file_u32(record + RSX_REPLAY_FILE_HEADER + capture->vertex_bytes +
                            i * 4u, index);
    }
    rsx_replay_file_u32(record + size - 8, rsx_replay_file_checksum(record, size - 8));
    memcpy(record + size - 4, "END1", 4);
    if (!writer->file) writer->file = fopen(path, "wbx");
    if (!writer->file) {
        fprintf(stderr, "[rsx-replay] payload open failed\n");
        writer->stopped = 1;
        return 0;
    }
    const int written = fwrite(record, 1, size, writer->file) == size;
    const int flushed = fflush(writer->file) == 0;
    if (!written || !flushed) {
        fprintf(stderr, "[rsx-replay] payload write failed\n");
        fclose(writer->file);
        writer->file = NULL;
        writer->stopped = 1;
        return 0;
    }
    writer->bytes += size;
    writer->records++;
    return 1;
}

static inline void rsx_replay_file_capture(const rsx_replay_capture* capture)
{
    static rsx_replay_file writer;
    rsx_replay_file_store(&writer, getenv("PS3RECOMP_RSX_REPLAY"),
        getenv("PS3RECOMP_RSX_REPLAY_PATH"), capture);
}
#endif
