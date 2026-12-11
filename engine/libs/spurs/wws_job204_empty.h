#ifndef WWS_JOB204_EMPTY_H
#define WWS_JOB204_EMPTY_H

#include <stdbool.h>
#include <stdint.h>

enum {
    WWS_JOB204_DESCRIPTOR_SIZE = 96,
    WWS_JOB204_LIST_SIZE = 48,
    WWS_JOB204_INPUT_SIZE = 0x380,
    WWS_JOB204_MATERIAL_SIZE = 0x180,
    WWS_JOB204_PARTITION_SIZE = 16,
    WWS_JOB204_MESH_INPUT_SIZE = 0x2400,
    WWS_JOB204_STATE_INPUT_SIZE = 0xC00,
    WWS_JOB204_RESULT_SIZE = 32,
    WWS_JOB204_QUEUE_STRIDE = 512,
    WWS_JOB204_QUEUE_LIMIT = 100,
};

typedef const uint8_t* (*wws_job204_read)(void* memory, uint32_t ea, uint32_t size);

typedef struct {
    uint32_t code_ea;
    uint32_t output_ea;
} wws_job204_empty;

typedef struct {
    uint32_t code_ea;
    uint32_t output_ea;
    const uint8_t* input;
    const uint8_t* material;
    const uint8_t* partition;
} wws_job204_inputs;

static inline uint32_t wws_job204_word(const uint8_t* p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline bool wws_job204_has_empty_ranges(const uint8_t* input, const uint8_t* material,
                                              const uint8_t* partition, wws_job204_read read, void* memory)
{
    /* Restrict the first trial to bucket zero and one partition. The historical false-empty
     * replay used bucket 27. In the admitted shape partitioning leaves the range unchanged. */
    if (wws_job204_word(material) != 0 || wws_job204_word(material + 4) > 3 ||
        wws_job204_word(partition) != 1 || wws_job204_word(partition + 4) != 0 ||
        wws_job204_word(partition + 12) != 0) return false;
    const uint32_t queue_ea = wws_job204_word(input);
    const uint32_t cursor_ea = wws_job204_word(input + 4);
    if ((queue_ea & 15u) || (cursor_ea & 3u)) return false;
    const uint8_t* cursor = read(memory, cursor_ea, 4);
    if (!cursor) return false;
    const uint32_t end_ea = wws_job204_word(cursor);
    if (end_ea <= queue_ea || end_ea - queue_ea > INT32_MAX ||
        (end_ea - queue_ea) % WWS_JOB204_QUEUE_STRIDE) return false;
    const uint32_t count = (end_ea - queue_ea) / WWS_JOB204_QUEUE_STRIDE;
    if (count > WWS_JOB204_QUEUE_LIMIT) return false;
    const uint8_t* queue = read(memory, queue_ea, count * WWS_JOB204_QUEUE_STRIDE);
    if (!queue) return false;
    const uint32_t key0 = wws_job204_word(input + 0x2C);
    const uint32_t key1 = wws_job204_word(input + 0x30);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* row = queue + i * WWS_JOB204_QUEUE_STRIDE;
        if (wws_job204_word(row) == key0 && wws_job204_word(row + 4) == key1 &&
            (row[0x0E] != row[0x10] || row[0x0F] != row[0x11])) return false;
    }
    return true;
}

static inline bool wws_job204_decode(uint32_t descriptor_ea, wws_job204_read read,
                                    void* memory, wws_job204_inputs* result)
{
    /* Invariant words of the captured four Reserve, four Use, Unreserve, Run descriptor.
     * Only the list EA and the 16 bytes of RunJob parameters vary. There is no ReqDepDec. */
    static const uint32_t command[] = {
        0x200, 0x10580100, 0x220, 0x68110200, 0x240, 0x8A090200, 0x260, 0x9C380100,
        0x56DCA400, 0x836300, 0xCC420, 0, 0x440, 0, 0x460, 0, 0x600, 0xF, 0xA00, 0,
    };
    if (descriptor_ea & 15u) return false;
    const uint8_t* desc = read(memory, descriptor_ea, WWS_JOB204_DESCRIPTOR_SIZE);
    if (!desc) return false;
    for (unsigned i = 0; i < sizeof command / sizeof command[0]; ++i) {
        if (i != 11 && wws_job204_word(desc + 4 * i) != command[i]) return false;
    }
    const uint32_t list_ea = wws_job204_word(desc + 0x2C);
    const uint32_t output_ea = wws_job204_word(desc + 0x50);
    if ((list_ea | output_ea) & 15u) return false;
    const uint8_t* list = read(memory, list_ea, WWS_JOB204_LIST_SIZE);
    if (!list || wws_job204_word(list) != WWS_JOB204_INPUT_SIZE ||
        wws_job204_word(list + 8) != WWS_JOB204_MATERIAL_SIZE ||
        wws_job204_word(list + 16) != WWS_JOB204_PARTITION_SIZE ||
        wws_job204_word(list + 24) != WWS_JOB204_MESH_INPUT_SIZE ||
        wws_job204_word(list + 32) != WWS_JOB204_STATE_INPUT_SIZE || wws_job204_word(list + 40)) return false;
    const uint32_t input_ea = wws_job204_word(list + 4);
    const uint32_t material_ea = wws_job204_word(list + 12);
    const uint32_t partition_ea = wws_job204_word(list + 20);
    const uint32_t mesh_ea = wws_job204_word(list + 28);
    const uint32_t state_ea = wws_job204_word(list + 36);
    if ((input_ea | material_ea | partition_ea | mesh_ea | state_ea) & 15u ||
        output_ea < WWS_JOB204_PARTITION_SIZE || output_ea - WWS_JOB204_PARTITION_SIZE != partition_ea) return false;
    const uint8_t* input = read(memory, input_ea, WWS_JOB204_INPUT_SIZE);
    const uint8_t* material = read(memory, material_ea, WWS_JOB204_MATERIAL_SIZE);
    const uint8_t* partition = read(memory, partition_ea, WWS_JOB204_PARTITION_SIZE);
    if (!input || !material || !partition || !read(memory, output_ea, WWS_JOB204_RESULT_SIZE)) return false;
    if (!read(memory, mesh_ea, WWS_JOB204_MESH_INPUT_SIZE) ||
        !read(memory, state_ea, WWS_JOB204_STATE_INPUT_SIZE)) return false;
    *result = (wws_job204_inputs){command[9], output_ea, input, material, partition};
    return true;
}

static inline bool wws_job204_find_empty(uint32_t descriptor_ea, wws_job204_read read,
                                        void* memory, wws_job204_empty* result)
{
    wws_job204_inputs job;
    if (!wws_job204_decode(descriptor_ea, read, memory, &job) ||
        !wws_job204_has_empty_ranges(job.input, job.material, job.partition, read, memory)) return false;
    *result = (wws_job204_empty){job.code_ea, job.output_ea};
    return true;
}

#endif
