/**
 * \file            test_main.c
 * \brief           LwPKT regression test, driven by golden test vectors
 *
 * The same file is built once per configuration in tests/<config>/lwpkt_opts.h.
 *
 * For every vector from tests/vectors/test_vectors.c whose wire format this build can
 * handle, the test:
 *
 *  1. Decodes the stream, fed in several ways (see feed_mode_t), and checks the result
 *     and, for valid packets, every decoded field.
 *  2. For valid packets, encodes the same fields with lwpkt_write and checks that the
 *     output is the vector stream, byte for byte.
 */
#include <stdio.h>
#include <string.h>
#include "lwpkt/lwpkt.h"
#include "test_vectors.h"

#if LWPKT_CFG_MAX_DATA_LEN != TV_GEN_MAX_DATA_LEN
#error "Test vectors assume LWPKT_CFG_MAX_DATA_LEN == TV_GEN_MAX_DATA_LEN"
#endif

/* Room for two of the longest packets back to back, plus a garbage prefix */
#define RB_SIZE              1024U

/* Most packets one decode run may report: back-to-back feeding sends two */
#define MAX_RESULTS_PER_FEED 4U

/* Check if the wire feature is enabled in the test vector */
#define HAS(tv, bit)         (((tv)->wire & (bit)) != 0U)

/* Print a failure for the current vector and leave the function with 1. "what" names the step that failed */
#define FAIL(tv, what, ...)                                                                                            \
    do {                                                                                                               \
        printf("FAIL [%s] %s: ", (tv)->name, (what));                                                                  \
        printf(__VA_ARGS__);                                                                                           \
        printf("\r\n");                                                                                                \
        return 1;                                                                                                      \
    } while (0)

/* Count a failed check in the local "failures" variable, for tests not driven by vectors */
#define CHECK(cond, msg)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s\r\n", (msg));                                                                              \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static lwpkt_t pkt;
static lwrb_t tx_rb, rx_rb;
static uint8_t tx_rb_data[RB_SIZE], rx_rb_data[RB_SIZE];

/**
 * \brief           Ways to deliver a vector stream to the parser
 */
typedef enum {
    FEED_WHOLE,          /*!< Whole stream in the RX buffer, then read */
    FEED_BYTE_BY_BYTE,   /*!< One byte per lwpkt_read call, like a slow UART */
    FEED_CHUNKED,        /*!< FEED_CHUNK_SIZE bytes per lwpkt_read call, so payload reads stop and resume mid-way */
    FEED_GARBAGE_PREFIX, /*!< Bytes that are not a START byte in front of the stream */
    FEED_BACK_TO_BACK,   /*!< Stream twice in a row, only for valid packets */
    FEED_COUNT,
} feed_mode_t;

static const char* const feed_mode_names[] = {
    [FEED_WHOLE] = "whole",
    [FEED_BYTE_BY_BYTE] = "byte-by-byte",
    [FEED_CHUNKED] = "chunked",
    [FEED_GARBAGE_PREFIX] = "garbage-prefix",
    [FEED_BACK_TO_BACK] = "back-to-back",
};

/* Bytes per write in FEED_CHUNKED. Not a divisor of typical lengths, so chunks end at many different places */
#define FEED_CHUNK_SIZE 7U

/* Noise on the line before the packet. Must never contain the START byte 0xAA */
static const uint8_t garbage[] = {0x00, 0x55, 0x12, 0xFF, 0x7F};

/**
 * \brief           Name of a result, for failure messages
 * \param[in]       res: Result
 * \return          Enum member name
 */
static const char*
result_name(lwpktr_t res) {
    switch (res) {
        case lwpktOK: return "lwpktOK";
        case lwpktERR: return "lwpktERR";
        case lwpktINPROG: return "lwpktINPROG";
        case lwpktVALID: return "lwpktVALID";
        case lwpktERRCRC: return "lwpktERRCRC";
        case lwpktERRSTOP: return "lwpktERRSTOP";
        case lwpktWAITDATA: return "lwpktWAITDATA";
        case lwpktERRMEM: return "lwpktERRMEM";
        default: return "unknown";
    }
}

/**
 * \brief           How this build handles one wire feature
 */
typedef struct {
    uint8_t bit;    /*!< TV_* bit of the feature */
    uint8_t parent; /*!< TV_* bit the feature depends on, 0 if none */
    int mode;       /*!< LWPKT_OFF, LWPKT_ON_STATIC or LWPKT_ON_DYNAMIC from the configuration */
} feature_t;

static const feature_t features[] = {
    {TV_ADDR, 0, LWPKT_CFG_USE_ADDR},
    {TV_ADDR_EXT, TV_ADDR, LWPKT_CFG_ADDR_EXTENDED},
    {TV_FLAGS, 0, LWPKT_CFG_USE_FLAGS},
    {TV_CMD, 0, LWPKT_CFG_USE_CMD},
    {TV_CMD_EXT, TV_CMD, LWPKT_CFG_CMD_EXTENDED},
    {TV_CRC, 0, LWPKT_CFG_USE_CRC},
    {TV_CRC32, TV_CRC, LWPKT_CFG_CRC32},
};

/**
 * \brief           Check if this build can receive and send the wire format of a vector
 *
 *                  A feature that is off must be absent from the wire, a static one must be
 *                  present, and a dynamic one can be either (the test switches it per vector).
 *                  A child feature (extended, CRC-32) is ignored when its parent is absent,
 *                  as it then has no effect on the stream.
 *
 * \param[in]       tv: Test vector
 * \return          `1` when the vector applies to this build, `0` otherwise
 */
static int
vector_matches_config(const tv_t* tv) {
    for (size_t idx = 0; idx < sizeof(features) / sizeof(features[0]); ++idx) {
        const feature_t* f = &features[idx];
        int on_wire = HAS(tv, f->bit);

        if (f->parent != 0 && !HAS(tv, f->parent)) {
            continue;
        }
        if ((f->mode == LWPKT_OFF && on_wire) || (f->mode == LWPKT_ON_STATIC && !on_wire)) {
            return 0;
        }
    }
    return 1;
}

/**
 * \brief           Switch the dynamic features of the instance to the wire format of a vector
 * \param[in]       tv: Test vector
 */
static void
configure_dynamic_features(const tv_t* tv) {
    (void)tv;
#if LWPKT_CFG_USE_ADDR == LWPKT_ON_DYNAMIC
    lwpkt_set_addr_enabled(&pkt, HAS(tv, TV_ADDR));
#endif
#if LWPKT_CFG_ADDR_EXTENDED == LWPKT_ON_DYNAMIC
    lwpkt_set_addr_extended_enabled(&pkt, HAS(tv, TV_ADDR_EXT));
#endif
#if LWPKT_CFG_USE_FLAGS == LWPKT_ON_DYNAMIC
    lwpkt_set_flags_enabled(&pkt, HAS(tv, TV_FLAGS));
#endif
#if LWPKT_CFG_USE_CMD == LWPKT_ON_DYNAMIC
    lwpkt_set_cmd_enabled(&pkt, HAS(tv, TV_CMD));
#endif
#if LWPKT_CFG_CMD_EXTENDED == LWPKT_ON_DYNAMIC
    lwpkt_set_cmd_extended_enabled(&pkt, HAS(tv, TV_CMD_EXT));
#endif
#if LWPKT_CFG_USE_CRC == LWPKT_ON_DYNAMIC
    lwpkt_set_crc_enabled(&pkt, HAS(tv, TV_CRC));
#endif
#if LWPKT_CFG_CRC32 == LWPKT_ON_DYNAMIC
    lwpkt_set_crc32_enabled(&pkt, HAS(tv, TV_CRC32));
#endif
}

/**
 * \brief           Start a vector from a clean instance and empty buffers
 * \param[in]       tv: Test vector
 * \param[in]       tx: TX ringbuffer for the instance, `NULL` for none
 */
static void
prepare_instance(const tv_t* tv, lwrb_t* tx) {
    lwpkt_init(&pkt, tx, &rx_rb);
    lwrb_reset(&tx_rb);
    lwrb_reset(&rx_rb);
    configure_dynamic_features(tv);
}

/**
 * \brief           Check the packet just received against the vector
 * \param[in]       tv: Test vector
 * \param[in]       what: Step name, for the failure message
 * \return          `0` when all fields match, `1` otherwise
 */
static int
check_decoded_fields(const tv_t* tv, const char* what) {
#if LWPKT_CFG_USE_ADDR
    if (HAS(tv, TV_ADDR) && lwpkt_get_from_addr(&pkt) != tv->from) {
        FAIL(tv, what, "from: expected 0x%08lX, got 0x%08lX", (unsigned long)tv->from,
             (unsigned long)lwpkt_get_from_addr(&pkt));
    }
    if (HAS(tv, TV_ADDR) && lwpkt_get_to_addr(&pkt) != tv->to) {
        FAIL(tv, what, "to: expected 0x%08lX, got 0x%08lX", (unsigned long)tv->to,
             (unsigned long)lwpkt_get_to_addr(&pkt));
    }
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
    if (HAS(tv, TV_FLAGS) && lwpkt_get_flags(&pkt) != tv->flags) {
        FAIL(tv, what, "flags: expected 0x%08lX, got 0x%08lX", (unsigned long)tv->flags,
             (unsigned long)lwpkt_get_flags(&pkt));
    }
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
    if (HAS(tv, TV_CMD) && lwpkt_get_cmd(&pkt) != tv->cmd) {
        FAIL(tv, what, "cmd: expected 0x%08lX, got 0x%08lX", (unsigned long)tv->cmd,
             (unsigned long)lwpkt_get_cmd(&pkt));
    }
#endif /* LWPKT_CFG_USE_CMD */
    if (lwpkt_get_data_len(&pkt) != tv->data_len) {
        FAIL(tv, what, "data length: expected %u, got %u", (unsigned)tv->data_len, (unsigned)lwpkt_get_data_len(&pkt));
    }
    if (tv->data_len > 0 && memcmp(lwpkt_get_data(&pkt), &tv->stream[tv->data_offset], tv->data_len) != 0) {
        FAIL(tv, what, "data bytes differ");
    }
    return 0;
}

/**
 * \brief           Everything the parser reported during one decode run
 */
typedef struct {
    lwpktr_t final[MAX_RESULTS_PER_FEED]; /*!< Results that ended a packet, valid or not */
    size_t final_count;                   /*!< Number of entries in final */
    lwpktr_t last;                        /*!< Result of the last lwpkt_read call */
} results_t;

/**
 * \brief           Call lwpkt_read once and record its result
 *
 *                  A valid packet is checked right away, because the next packet
 *                  received overwrites its fields.
 *
 * \param[in]       tv: Test vector
 * \param[in]       what: Step name, for the failure message
 * \param[in,out]   results: Results so far
 * \return          `0` on success, `1` on failure
 */
static int
read_and_record(const tv_t* tv, const char* what, results_t* results) {
    lwpktr_t res = lwpkt_read(&pkt);

    results->last = res;
    if (res == lwpktINPROG || res == lwpktWAITDATA) {
        return 0; /* Still waiting for more bytes */
    }
    if (results->final_count == MAX_RESULTS_PER_FEED) {
        FAIL(tv, what, "more packets reported than fed");
    }
    results->final[results->final_count++] = res;
    return res == lwpktVALID ? check_decoded_fields(tv, what) : 0;
}

/**
 * \brief           Feed a vector to the parser and check what it reports
 *
 *                  Expectations per vector result:
 *                   - lwpktVALID: one valid packet per copy of the stream, every field as in
 *                     the vector, and no other final result
 *                   - lwpktINPROG: no final result, the parser still waits for more bytes
 *                   - any error: the first final result is that error
 *
 * \param[in]       tv: Test vector
 * \param[in]       mode: How to deliver the stream
 * \return          `0` on success, `1` on failure
 */
static int
run_decode(const tv_t* tv, feed_mode_t mode) {
    static uint8_t input[RB_SIZE];
    const char* what = feed_mode_names[mode];
    size_t copies = (mode == FEED_BACK_TO_BACK) ? 2U : 1U;
    size_t input_len = 0, chunk_size;
    results_t results = {0};

    prepare_instance(tv, &tx_rb);

    /* Build the bytes "received on the line" */

    /* Add the random garbage prefix if requested */
    if (mode == FEED_GARBAGE_PREFIX) {
        memcpy(&input[input_len], garbage, sizeof(garbage));
        input_len += sizeof(garbage);
    }

    /* Add the actual test vector stream, possibly multiple copies */
    for (size_t idx = 0; idx < copies; ++idx) {
        memcpy(&input[input_len], tv->stream, tv->stream_len);
        input_len += tv->stream_len;
    }

    /*
     * Deliver them in chunks, reading after each chunk. lwpkt_read returns on every
     * final result and leaves the remaining bytes in the RX buffer, so it is called
     * until the buffer is empty.
     */
    if (mode == FEED_BYTE_BY_BYTE) {
        chunk_size = 1U;
    } else if (mode == FEED_CHUNKED) {
        chunk_size = FEED_CHUNK_SIZE;
    } else {
        chunk_size = input_len;
    }
    for (size_t pos = 0; pos < input_len; pos += chunk_size) {
        size_t chunk_len = (input_len - pos) < chunk_size ? (input_len - pos) : chunk_size;

        lwrb_write(&rx_rb, &input[pos], chunk_len);
        do {
            if (read_and_record(tv, what, &results) != 0) {
                return 1;
            }
        } while (lwrb_get_full(&rx_rb) > 0);
    }

    /* Compare with the expectation */
    if (tv->exp_res == lwpktVALID) {
        if (results.final_count != copies) {
            FAIL(tv, what, "expected %u valid packet(s), got %u final result(s)", (unsigned)copies,
                 (unsigned)results.final_count);
        }
        for (size_t idx = 0; idx < results.final_count; ++idx) {
            if (results.final[idx] != lwpktVALID) {
                FAIL(tv, what, "result %u: expected lwpktVALID, got %s", (unsigned)idx,
                     result_name(results.final[idx]));
            }
        }
    } else if (tv->exp_res == lwpktINPROG) {
        if (results.final_count != 0 || results.last != lwpktINPROG) {
            FAIL(tv, what, "expected lwpktINPROG and no final result, got %s after %u final result(s)",
                 result_name(results.last), (unsigned)results.final_count);
        }
    } else {
        if (results.final_count == 0 || results.final[0] != tv->exp_res) {
            FAIL(tv, what, "expected %s, got %s", result_name(tv->exp_res),
                 result_name(results.final_count > 0 ? results.final[0] : results.last));
        }
    }
    return 0;
}

/**
 * \brief           Print a byte buffer as hex, for failure messages
 * \param[in]       label: Text in front of the bytes
 * \param[in]       data: Bytes to print
 * \param[in]       len: Number of bytes
 */
static void
print_hex(const char* label, const uint8_t* data, size_t len) {
    printf("  %s (%u):", label, (unsigned)len);
    for (size_t idx = 0; idx < len; ++idx) {
        printf(" %02X", (unsigned)data[idx]);
    }
    printf("\r\n");
}

/**
 * \brief           Prepare the instance to send the fields of a vector
 * \param[in]       tv: Test vector
 * \param[in]       tx: TX ringbuffer for the instance, `NULL` for none
 */
static void
prepare_encode(const tv_t* tv, lwrb_t* tx) {
    prepare_instance(tv, tx);
#if LWPKT_CFG_USE_ADDR
    lwpkt_set_addr(&pkt, (lwpkt_addr_t)tv->from); /* Write functions send the instance address as "from" */
#endif                                            /* LWPKT_CFG_USE_ADDR */
}

/**
 * \brief           Encode the fields of a valid vector and compare with its stream
 * \param[in]       tv: Test vector, must expect lwpktVALID
 * \return          `0` on success, `1` on failure
 */
static int
run_encode(const tv_t* tv) {
    static uint8_t written[RB_SIZE];
    size_t written_len;
    lwpktr_t res;

    prepare_encode(tv, &tx_rb);
    res = lwpkt_write(&pkt,
#if LWPKT_CFG_USE_ADDR
                      (lwpkt_addr_t)tv->to,
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
                      tv->flags,
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
                      tv->cmd,
#endif /* LWPKT_CFG_USE_CMD */
                      &tv->stream[tv->data_offset], tv->data_len);
    if (res != lwpktOK) {
        FAIL(tv, "encode", "lwpkt_write returned %s", result_name(res));
    }

    written_len = lwrb_read(&tx_rb, written, sizeof(written));
    if (written_len != tv->stream_len || memcmp(written, tv->stream, written_len) != 0) {
        print_hex("expected", tv->stream, tv->stream_len);
        print_hex("written ", written, written_len);
        FAIL(tv, "encode", "lwpkt_write output differs from vector");
    }
    return 0;
}

/* Fills the in-place buffer before every write, to see which bytes were touched */
#define INPLACE_FILL_BYTE 0xEEU

/**
 * \brief           Put the vector payload in a buffer and build the packet around it
 *
 *                  Buffer layout: [ headroom | payload | tailroom ], every byte outside
 *                  the payload set to \ref INPLACE_FILL_BYTE first.
 *
 * \param[in]       tv: Test vector
 * \param[out]      buf: Buffer, at least headroom + payload + tailroom bytes
 * \param[in]       headroom: Bytes in front of the payload
 * \param[in]       tailroom: Bytes after the payload
 * \param[out]      out_ptr: Packet start, from lwpkt_write_inplace
 * \param[out]      out_len: Packet length, from lwpkt_write_inplace
 * \return          Result of lwpkt_write_inplace
 */
static lwpktr_t
write_inplace(const tv_t* tv, uint8_t* buf, size_t headroom, size_t tailroom, uint8_t** out_ptr, size_t* out_len) {
    uint8_t* data = &buf[headroom];

    memset(buf, INPLACE_FILL_BYTE, headroom + tv->data_len + tailroom);
    memcpy(data, &tv->stream[tv->data_offset], tv->data_len);
    return lwpkt_write_inplace(&pkt,
#if LWPKT_CFG_USE_ADDR
                               (lwpkt_addr_t)tv->to,
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
                               tv->flags,
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
                               tv->cmd,
#endif /* LWPKT_CFG_USE_CMD */
                               data, tv->data_len, headroom, tailroom, out_ptr, out_len);
}

/**
 * \brief           Find the first byte in buf[start, end) that is no longer \ref INPLACE_FILL_BYTE
 * \param[in]       buf: Buffer
 * \param[in]       start: First offset to check
 * \param[in]       end: One past the last offset to check
 * \return          Offset of the changed byte, `end` if none changed
 */
static size_t
find_changed_byte(const uint8_t* buf, size_t start, size_t end) {
    for (size_t idx = start; idx < end; ++idx) {
        if (buf[idx] != INPLACE_FILL_BYTE) {
            return idx;
        }
    }
    return end;
}

/**
 * \brief           Check if a vector holds the longest header of its wire format
 *
 *                  The generator gives these vectors every field at its largest value
 *                  and the longest payload.
 *
 * \param[in]       tv: Test vector
 * \return          `1` for such a vector, `0` otherwise
 */
static int
is_longest_header_vector(const tv_t* tv) {
    const char* suffix = "/max_fields";
    size_t name_len = strlen(tv->name), suffix_len = strlen(suffix);

    return name_len >= suffix_len && strcmp(&tv->name[name_len - suffix_len], suffix) == 0;
}

/**
 * \brief           Build the packet of a valid vector in place and check it
 *
 *                  1. lwpkt_get_max_header_size / lwpkt_get_max_footer_size cover this packet,
 *                     and equal it for the longest header of the format
 *                  2. With that room, the packet is the vector stream, ends right before the
 *                     payload start, and no byte outside it is touched
 *                  3. Exactly enough room works, one byte less headroom or tailroom gives
 *                     lwpktERRMEM and leaves the buffer untouched
 *
 * \param[in]       tv: Test vector, must expect lwpktVALID
 * \return          `0` on success, `1` on failure
 */
static int
run_encode_inplace(const tv_t* tv) {
    static uint8_t buf[RB_SIZE];
    const size_t hdr_len = tv->data_offset;
    const size_t ftr_len = tv->stream_len - tv->data_offset - tv->data_len;
    size_t max_hdr, max_ftr, out_len, pkt_start, pkt_end, buf_end;
    uint8_t* out_ptr;
    lwpktr_t res;

    prepare_encode(tv, NULL); /* In-place write must not need a TX ringbuffer */

    /* 1. Maximum sizes */
    max_hdr = lwpkt_get_max_header_size(&pkt);
    max_ftr = lwpkt_get_max_footer_size(&pkt);
    if (hdr_len > max_hdr) {
        FAIL(tv, "inplace", "header is %u bytes, lwpkt_get_max_header_size says %u", (unsigned)hdr_len,
             (unsigned)max_hdr);
    }
    if (is_longest_header_vector(tv) && hdr_len != max_hdr) {
        FAIL(tv, "inplace", "longest header is %u bytes, lwpkt_get_max_header_size says %u", (unsigned)hdr_len,
             (unsigned)max_hdr);
    }
    if (ftr_len != max_ftr) { /* Footer length only depends on the features */
        FAIL(tv, "inplace", "footer is %u bytes, lwpkt_get_max_footer_size says %u", (unsigned)ftr_len,
             (unsigned)max_ftr);
    }

    /* 2. Room as the maximum size functions say */
    res = write_inplace(tv, buf, max_hdr, max_ftr, &out_ptr, &out_len);
    if (res != lwpktOK) {
        FAIL(tv, "inplace", "lwpkt_write_inplace returned %s", result_name(res));
    }
    if (out_ptr != &buf[max_hdr - hdr_len] || out_len != tv->stream_len) {
        FAIL(tv, "inplace", "packet at offset %d with length %u, expected offset %u with length %u",
             out_ptr != NULL ? (int)(out_ptr - buf) : -1, (unsigned)out_len, (unsigned)(max_hdr - hdr_len),
             (unsigned)tv->stream_len);
    }
    if (memcmp(out_ptr, tv->stream, out_len) != 0) {
        print_hex("expected", tv->stream, tv->stream_len);
        print_hex("written ", out_ptr, out_len);
        FAIL(tv, "inplace", "lwpkt_write_inplace output differs from vector");
    }
    pkt_start = max_hdr - hdr_len;
    pkt_end = pkt_start + out_len;
    buf_end = max_hdr + tv->data_len + max_ftr;
    if (find_changed_byte(buf, 0, pkt_start) != pkt_start || find_changed_byte(buf, pkt_end, buf_end) != buf_end) {
        FAIL(tv, "inplace", "a byte outside the packet was changed");
    }

    /* 3. Exactly enough room, then one byte too little on either side */
    res = write_inplace(tv, buf, hdr_len, ftr_len, &out_ptr, &out_len);
    if (res != lwpktOK || out_ptr != buf || memcmp(buf, tv->stream, tv->stream_len) != 0) {
        FAIL(tv, "inplace", "exact headroom %u and tailroom %u: returned %s or wrong packet", (unsigned)hdr_len,
             (unsigned)ftr_len, result_name(res));
    }
    res = write_inplace(tv, buf, hdr_len - 1U, ftr_len, &out_ptr, &out_len);
    if (res != lwpktERRMEM || out_ptr != NULL || out_len != 0
        || find_changed_byte(buf, 0, hdr_len - 1U) != hdr_len - 1U) {
        FAIL(tv, "inplace", "headroom one byte short: expected lwpktERRMEM and untouched buffer, got %s",
             result_name(res));
    }
    if (ftr_len > 0) {
        res = write_inplace(tv, buf, hdr_len, ftr_len - 1U, &out_ptr, &out_len);
        if (res != lwpktERRMEM || out_ptr != NULL || out_len != 0
            || find_changed_byte(buf, 0, hdr_len) != hdr_len) {
            FAIL(tv, "inplace", "tailroom one byte short: expected lwpktERRMEM and untouched buffer, got %s",
                 result_name(res));
        }
    }
    return 0;
}

/**
 * \brief           Call lwpkt_write_inplace with fixed field values, 16 bytes of room on each side
 * \param[in]       instance: Packet instance, may be `NULL`
 * \param[in]       data: Payload pointer, may be `NULL`
 * \param[out]      out_ptr: Packet start output, may be `NULL`
 * \param[out]      out_len: Packet length output, may be `NULL`
 * \return          Result of lwpkt_write_inplace
 */
static lwpktr_t
call_inplace(const lwpkt_t* instance, uint8_t* data, uint8_t** out_ptr, size_t* out_len) {
    return lwpkt_write_inplace(instance,
#if LWPKT_CFG_USE_ADDR
                               0x12,
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
                               0x34,
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
                               0x56,
#endif /* LWPKT_CFG_USE_CMD */
                               data, 0, 16, 16, out_ptr, out_len);
}

/**
 * \brief           Invalid parameters are rejected, and the outputs are cleared
 * \return          Number of failed checks
 */
static size_t
run_inplace_invalid_params(void) {
    uint8_t buf[64];
    uint8_t* data = &buf[sizeof(buf) / 2];
    uint8_t* out_ptr = buf;
    size_t out_len = 1;
    size_t failures = 0;

    lwpkt_init(&pkt, &tx_rb, &rx_rb);

    CHECK(call_inplace(NULL, data, &out_ptr, &out_len) == lwpktERR, "[invalid parameters] pkt NULL must return lwpktERR");
    CHECK(out_ptr == NULL && out_len == 0, "[invalid parameters] outputs must be cleared on failure");
    CHECK(call_inplace(&pkt, NULL, &out_ptr, &out_len) == lwpktERR, "[invalid parameters] data NULL must return lwpktERR");
    CHECK(call_inplace(&pkt, data, NULL, &out_len) == lwpktERR, "[invalid parameters] out_ptr NULL must return lwpktERR");
    CHECK(call_inplace(&pkt, data, &out_ptr, NULL) == lwpktERR, "[invalid parameters] out_len NULL must return lwpktERR");
    CHECK(call_inplace(&pkt, data, &out_ptr, &out_len) == lwpktOK, "[invalid parameters] valid parameters must return lwpktOK");
    CHECK(lwpkt_get_max_header_size(NULL) == 0, "[invalid parameters] lwpkt_get_max_header_size(NULL) must return 0");
    CHECK(lwpkt_get_max_footer_size(NULL) == 0, "[invalid parameters] lwpkt_get_max_footer_size(NULL) must return 0");

    return failures;
}

/**
 * \brief           Call lwpkt_write with fixed field values and a short payload
 * \return          Result of lwpkt_write
 */
static lwpktr_t
call_write(void) {
    static const uint8_t payload[] = {0x01, 0x02, 0x03};

    return lwpkt_write(&pkt,
#if LWPKT_CFG_USE_ADDR
                       0x12,
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
                       0x34,
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
                       0x56,
#endif /* LWPKT_CFG_USE_CMD */
                       payload, sizeof(payload));
}

/**
 * \brief           An instance without TX or RX ringbuffer rejects the functions that need it
 *
 *                  In-place write without TX ringbuffer is covered by every valid vector.
 *
 * \return          Number of failed checks
 */
static size_t
run_missing_ringbuffers(void) {
    size_t failures = 0;

    lwrb_reset(&tx_rb);
    lwrb_reset(&rx_rb);

    /* Instance used for in-place write only */
    lwpkt_init(&pkt, NULL, &rx_rb);
    CHECK(call_write() == lwpktERR, "[no TX ringbuffer] lwpkt_write must return lwpktERR");

    /* Transmit-only instance, with a byte waiting in an RX buffer it does not own */
    lwpkt_init(&pkt, &tx_rb, NULL);
    lwrb_write(&rx_rb, "\xAA", 1);
    CHECK(lwpkt_read(&pkt) == lwpktERR, "[no RX ringbuffer] lwpkt_read must return lwpktERR");
    CHECK(lwpkt_process(&pkt, 0) == lwpktERR, "[no RX ringbuffer] lwpkt_process must return lwpktERR");
    CHECK(call_write() == lwpktOK, "[no RX ringbuffer] lwpkt_write must still work");
    CHECK(lwrb_get_full(&rx_rb) == 1, "[no RX ringbuffer] RX buffer must not be touched");
    return failures;
}

int
main(void) {
    size_t matched_valid = 0, matched_error = 0, failures = 0;

    /* Our ring buffers for TX and RX for lwpkt instance */
    lwrb_init(&tx_rb, tx_rb_data, sizeof(tx_rb_data));
    lwrb_init(&rx_rb, rx_rb_data, sizeof(rx_rb_data));

    printf("LwPKT vector test: %u vectors available\r\n", (unsigned)test_vectors_count);

    /* Process all raw test vectors here */
    for (size_t idx = 0; idx < test_vectors_count; ++idx) {
        const tv_t* tv = &test_vectors[idx];
        int is_valid = tv->exp_res == lwpktVALID;

        /* Execute vector only if it matches the current LwPKT configuration */
        if (!vector_matches_config(tv)) {
            continue;
        }
        if (is_valid) {
            ++matched_valid;
        } else {
            ++matched_error;
        }

        for (feed_mode_t mode = FEED_WHOLE; mode < FEED_COUNT; ++mode) {
            /*
             * After an error the parser resynchronizes on the next START byte, which
             * may be inside the rest of the broken packet. Two broken packets in a row
             * therefore have no single correct outcome.
             */
            if (mode == FEED_BACK_TO_BACK && !is_valid) {
                continue;
            }
            failures += (size_t)run_decode(tv, mode);
        }
        if (is_valid) {
            failures += (size_t)run_encode(tv);
            failures += (size_t)run_encode_inplace(tv);
        }
    }

    /* Parameter checks of lwpkt_write_inplace, independent of the vectors */
    failures += run_inplace_invalid_params();
    failures += run_missing_ringbuffers();

    printf("Matched %u valid and %u error vectors, %u failure(s)\r\n", (unsigned)matched_valid, (unsigned)matched_error,
           (unsigned)failures);

    /* A filter bug that skips every vector must not look like a passing test */
    if (matched_valid == 0 || matched_error == 0) {
        printf("FAIL: configuration matched no valid or no error vectors\r\n");
        return 1;
    }
    return failures == 0 ? 0 : 1;
}
