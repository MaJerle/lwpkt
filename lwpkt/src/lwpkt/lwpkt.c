/**
 * \file            lwpkt.c
 * \brief           Lightweight packet protocol
 */

/*
 * Copyright (c) 2026 Tilen MAJERLE
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE
 * AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * This file is part of LwPKT - Lightweight packet protocol library.
 *
 * Author:          Tilen MAJERLE <tilen@majerle.eu>
 * Version:         v2.1.0
 */
#include <stdint.h>
#include <string.h>
#include "lwpkt/lwpkt.h"
#include "lwrb/lwrb.h"

/* Validate user configuration */
#if LWPKT_CFG_ADDR_EXTENDED && !LWPKT_CFG_USE_ADDR
#error "LWPKT_CFG_ADDR_EXTENDED must be disabled if LWPKT_CFG_USE_ADDR is not enabled"
#endif
#if LWPKT_CFG_CMD_EXTENDED && !LWPKT_CFG_USE_CMD
#error "LWPKT_CFG_CMD_EXTENDED must be disabled if LWPKT_CFG_USE_CMD is not enabled"
#endif
#if LWPKT_CFG_CRC32 && !LWPKT_CFG_USE_CRC
#error "LWPKT_CFG_CRC32 must be disabled if LWPKT_CFG_USE_CRC is not enabled"
#endif

/* Start and STOP bytes definition */
#define LWPKT_START_BYTE     0xAAU
#define LWPKT_STOP_BYTE      0x55U
#define LWPKT_MSB_BIT        0x80U
#define LWPKT_7LSB_BITS_MASK 0x7FU

/* Polynomial */
#define CRC_POLY_32          0xEDB88320UL /* Reversed 0x04C11DB7 */
#define CRC_POLY_8           0x8CUL

/**
 * \brief           Maximum number of 7-bit encoded bytes needed to represent \c max_val,
 *                  used to cap the number of continuation bytes any variable-length
 *                  encoded field may consume.
 *
 *                  Any encoding longer than this must already describe a value bigger
 *                  than \c max_val, so it can be rejected before the byte count could
 *                  ever shift a value by an out-of-range amount (undefined behavior).
 */
#define LWPKT_VAR_LEN_MAX_ENC_BYTES(max_val)                                                                           \
    ((uint32_t)(max_val) < (1UL << 7)    ? 1U                                                                          \
     : (uint32_t)(max_val) < (1UL << 14) ? 2U                                                                          \
     : (uint32_t)(max_val) < (1UL << 21) ? 3U                                                                          \
     : (uint32_t)(max_val) < (1UL << 28) ? 4U                                                                          \
                                         : 5U)

/* Maximum number of encoding bytes for each of the field */
#define LWPKT_LEN_MAX_ENC_BYTES   LWPKT_VAR_LEN_MAX_ENC_BYTES(LWPKT_CFG_MAX_DATA_LEN)
#define LWPKT_ADDR_MAX_ENC_BYTES  LWPKT_VAR_LEN_MAX_ENC_BYTES(0xFFFFFFFFUL)
#define LWPKT_CMD_MAX_ENC_BYTES   LWPKT_VAR_LEN_MAX_ENC_BYTES(0xFFFFFFFFUL)
#define LWPKT_FLAGS_MAX_ENC_BYTES LWPKT_VAR_LEN_MAX_ENC_BYTES(0xFFFFFFFFUL)

/* Longest possible header: START, FROM, TO, FLAGS, CMD and LEN (LEN sized for any 32-bit value) */
#define LWPKT_HDR_MAX_LEN                                                                                              \
    (1U + 2U * LWPKT_ADDR_MAX_ENC_BYTES + LWPKT_FLAGS_MAX_ENC_BYTES + LWPKT_CMD_MAX_ENC_BYTES                          \
     + LWPKT_VAR_LEN_MAX_ENC_BYTES(0xFFFFFFFFUL))

/* Longest possible footer: CRC-32 and STOP */
#define LWPKT_FTR_MAX_LEN (4U + 1U)

#if LWPKT_CFG_USE_CRC
#define INIT_CRC(pkt, crc) prv_crc_init((pkt), (crc))
#define ADD_IN_TO_CRC(pkt, crc, val, len)                                                                              \
    do {                                                                                                               \
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {                           \
            prv_crc_in((pkt), (crc), (val), (len));                                                                    \
        }                                                                                                              \
    } while (0)
#define CRC_DATA_LEN(pkt) (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32) ? 4 : 1)
#else /* LWPKT_CFG_USE_CRC */
#define INIT_CRC(pkt, crc)
#define ADD_IN_TO_CRC(pkt, crc, val, len)
#endif /* !LWPKT_CFG_USE_CRC */

#if LWPKT_CFG_USE_EVT
#define SEND_EVT(pkt, event)                                                                                           \
    do {                                                                                                               \
        if ((pkt)->evt_fn != NULL) {                                                                                   \
            (pkt)->evt_fn((pkt), (event));                                                                             \
        }                                                                                                              \
    } while (0)
#else /* LWPKT_CFG_USE_EVT */
#define SEND_EVT(pkt, event)
#endif /* !LWPKT_CFG_USE_EVT */

/* Flags for dynamically settable features in the library */
#define LWPKT_FLAG_USE_CRC       ((uint8_t)0x01)
#define LWPKT_FLAG_CRC32         ((uint8_t)0x02)
#define LWPKT_FLAG_USE_ADDR      ((uint8_t)0x04)
#define LWPKT_FLAG_ADDR_EXTENDED ((uint8_t)0x08)
#define LWPKT_FLAG_USE_CMD       ((uint8_t)0x10)
#define LWPKT_FLAG_CMD_EXTENDED  ((uint8_t)0x20)
#define LWPKT_FLAG_USE_FLAGS     ((uint8_t)0x40)

/* Checks if feature is enabled for specific pkt instance */
#define CHECK_FEATURE_CONFIG_MODE_ENABLED(_pkt_, _feature_, _flag_)                                                    \
    (0                                   /* For alignment purpose only */                                              \
     || ((_feature_) == LWPKT_ON_STATIC) /* LWPKT_ON_STATIC == feature is globally enabled */                          \
     || ((_feature_) == LWPKT_ON_DYNAMIC && ((_pkt_)->flags & (_flag_))) /* LWPKT_ON_DYNAMIC == feature is dynamically \
                                                                            enabled */                                 \
    )

/**
 * \brief           Calculates the number of bytes required to encode the number
 * \param           len_var: Length to calculate
 * \return          Number of bytes
 */
static uint32_t
prv_calc_num_bytes_for_len(uint32_t len_var) {
    uint32_t len = 0;
    do {
        ++len;
        len_var >>= (uint8_t)7U;
    } while (len_var > 0U);
    return len;
}

/**
 * \brief           Set next state
 *
 * \param           pkt
 * \param           state
 */
static void
prv_pkt_set_state(lwpkt_t* pkt, lwpkt_state_t state) {
    pkt->m.state = state;
    pkt->m.index = 0;
}

/**
 * \brief           Reset the internal structure
 *
 * \param           pkt: LwPKT object to reset
 */
static void
prv_pkt_reset(lwpkt_t* pkt) {
    LWPKT_MEMSET(&pkt->m, 0x00, sizeof(pkt->m));
    pkt->m.state = LWPKT_STATE_START;
}

#if LWPKT_CFG_USE_CRC

/**
 * \brief           Calculate one bloc of data
 *
 * \param           crc_curr: Latest CRC object to continue from
 * \param           new_entry: New value to add to CRC
 * \param           poly: Polynomial to use
 * \return          New current crc value
 */
static uint32_t
prv_crc_calc_one(uint32_t crc_curr, uint32_t new_entry, uint32_t poly) {
    for (uint8_t bit_idx = 0; bit_idx < 8U; ++bit_idx) {
        uint8_t mix = (uint8_t)(crc_curr ^ new_entry) & 0x01U;
        crc_curr >>= 1U;
        if (mix > 0) {
            crc_curr ^= poly;
        }
        new_entry >>= 0x01U;
    }
    return crc_curr;
}

/**
 * \brief           Add new value to CRC instance
 * \param           pkt: LwPKT object
 * \param[in]       crcobj: CRC instance
 * \param[in]       inp: Input data in byte format
 * \param[in]       len: Number of bytes to process
 * \return          Current CRC calculated value after all bytes or `0` on error input data
 */
static uint32_t
prv_crc_in(const lwpkt_t* pkt, lwpkt_crc_t* crcobj, const void* inp, const size_t len) {
    const uint8_t* p_data = inp;

    if (crcobj == NULL || p_data == NULL || len == 0) {
        return 0;
    }

    for (size_t idx = 0; idx < len; ++idx, ++p_data) {
        crcobj->crc = prv_crc_calc_one(
            crcobj->crc, *p_data,
            CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32) ? CRC_POLY_32 : CRC_POLY_8);
    }
    return crcobj->crc;
}

/**
 * \brief           Finish the CRC calculation.
 * When configured to CRC-32 bit, inverse the output
 *
 * \param           pkt: LwPKT object
 * \param           crcobj: CRC object
 * \return          CRC result
 */
static uint32_t
prv_crc_finish(const lwpkt_t* pkt, lwpkt_crc_t* crcobj) {
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32)) {
        crcobj->crc ^= 0xFFFFFFFFUL;
    }
    return crcobj->crc;
}

/**
 * \brief           Initialize CRC instance to default values
 * \param           pkt: LwPKT object
 * \param[in]       crcobj: CRC instance
 */
static void
prv_crc_init(const lwpkt_t* pkt, lwpkt_crc_t* crcobj) {
    (void)pkt;
    LWPKT_MEMSET(crcobj, 0x00, sizeof(*crcobj));

    /* Set default value */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32)) {
        crcobj->crc = 0xFFFFFFFFUL;
    }
}

#endif /* LWPKT_CFG_USE_CRC */

/**
 * \brief           Values of the header fields of one outgoing packet.
 *                  Fields of disabled features are ignored.
 */
typedef struct {
    uint32_t from;  /*!< Sender address */
    uint32_t to;    /*!< Receiver address */
    uint32_t flags; /*!< Custom flags */
    uint32_t cmd;   /*!< Command */
    size_t len;     /*!< Payload length */
} prv_hdr_fields_t;

/**
 * \brief           Encode a number as 7-bit groups, least significant group first,
 *                  with the MSB set on every byte but the last one
 * \param[in]       value: Number to encode
 * \param[out]      out: Output buffer, at least 5 bytes
 * \return          Number of bytes written
 */
static size_t
prv_encode_var(uint32_t value, uint8_t* out) {
    size_t cnt = 0;
    do {
        out[cnt++] = (uint8_t)((value & LWPKT_7LSB_BITS_MASK) | (value > LWPKT_7LSB_BITS_MASK ? LWPKT_MSB_BIT : 0U));
        value >>= 7U;
    } while (value > 0U);
    return cnt;
}

/**
 * \brief           Calculate header and footer length of a packet,
 *                  according to the features enabled for the instance.
 *
 *                  This is the only place that knows the packet layout sizes:
 *                  every write function and the maximum size functions use it.
 *
 * \param[in]       pkt: Packet instance
 * \param[in]       fields: Header field values
 * \param[out]      hdr_len: Header length: START, FROM, TO, FLAGS, CMD and LEN
 * \param[out]      ftr_len: Footer length: CRC and STOP
 */
static void
prv_calc_hdr_ftr_len(const lwpkt_t* pkt, const prv_hdr_fields_t* fields, size_t* hdr_len, size_t* ftr_len) {
    size_t hdr = 1U; /* START */
    size_t ftr = 1U; /* STOP */

    (void)pkt;
#if LWPKT_CFG_USE_ADDR
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_ADDR, LWPKT_FLAG_USE_ADDR)) {
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
            hdr += prv_calc_num_bytes_for_len(fields->from) + prv_calc_num_bytes_for_len(fields->to);
        } else {
            hdr += 2U;
        }
    }
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_FLAGS, LWPKT_FLAG_USE_FLAGS)) {
        hdr += prv_calc_num_bytes_for_len(fields->flags);
    }
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CMD, LWPKT_FLAG_USE_CMD)) {
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
            hdr += prv_calc_num_bytes_for_len(fields->cmd);
        } else {
            hdr += 1U;
        }
    }
#endif /* LWPKT_CFG_USE_CMD */
    hdr += prv_calc_num_bytes_for_len((uint32_t)fields->len);
#if LWPKT_CFG_USE_CRC
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
        ftr += CRC_DATA_LEN(pkt);
    }
#endif /* LWPKT_CFG_USE_CRC */

    *hdr_len = hdr;
    *ftr_len = ftr;
}

/**
 * \brief           Write the packet header: START, FROM, TO, FLAGS, CMD and LEN
 * \param[in]       pkt: Packet instance
 * \param[in]       fields: Header field values
 * \param[out]      out: Output buffer, as long as \ref prv_calc_hdr_ftr_len says
 * \return          Number of bytes written
 */
static size_t
prv_build_header(const lwpkt_t* pkt, const prv_hdr_fields_t* fields, uint8_t* out) {
    size_t pos = 0;

    (void)pkt;
    /* Start byte */
    out[pos++] = LWPKT_START_BYTE;

#if LWPKT_CFG_USE_ADDR
    /* Address fields */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_ADDR, LWPKT_FLAG_USE_ADDR)) {
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
            pos += prv_encode_var(fields->from, &out[pos]);
            pos += prv_encode_var(fields->to, &out[pos]);
        } else {
            out[pos++] = (uint8_t)fields->from;
            out[pos++] = (uint8_t)fields->to;
        }
    }
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
    /* Flags field */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_FLAGS, LWPKT_FLAG_USE_FLAGS)) {
        pos += prv_encode_var(fields->flags, &out[pos]);
    }
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
    /* Command field */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CMD, LWPKT_FLAG_USE_CMD)) {
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
            pos += prv_encode_var(fields->cmd, &out[pos]);
        } else {
            out[pos++] = (uint8_t)fields->cmd;
        }
    }
#endif /* LWPKT_CFG_USE_CMD */

    /* Data length */
    pos += prv_encode_var((uint32_t)fields->len, &out[pos]);
    return pos;
}

/**
 * \brief           Write the packet footer: CRC and STOP
 *
 *                  The CRC covers the header without its START byte, followed by the data.
 *
 * \param[in]       pkt: Packet instance
 * \param[in]       hdr: Header, as written by \ref prv_build_header
 * \param[in]       hdr_len: Header length
 * \param[in]       data: Payload, may be `NULL` when `len == 0`
 * \param[in]       len: Payload length
 * \param[out]      out: Output buffer, as long as \ref prv_calc_hdr_ftr_len says
 * \return          Number of bytes written
 */
static size_t
prv_build_footer(const lwpkt_t* pkt, const uint8_t* hdr, size_t hdr_len, const uint8_t* data, size_t len,
                 uint8_t* out) {
    size_t pos = 0;

#if LWPKT_CFG_USE_CRC
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
        lwpkt_crc_t crc;
        uint32_t crc_val;

        /* Compute the CRC over all data */
        prv_crc_init(pkt, &crc);
        prv_crc_in(pkt, &crc, &hdr[1], hdr_len - 1U);
        prv_crc_in(pkt, &crc, data, len);
        crc_val = prv_crc_finish(pkt, &crc);

        /* Sent LSB first */
        for (size_t idx = 0; idx < CRC_DATA_LEN(pkt); ++idx, crc_val >>= 8U) {
            out[pos++] = (uint8_t)(crc_val & 0xFFU);
        }
    }
#else  /* LWPKT_CFG_USE_CRC */
    (void)pkt;
    (void)hdr;
    (void)hdr_len;
    (void)data;
    (void)len;
#endif /* !LWPKT_CFG_USE_CRC */
    out[pos++] = LWPKT_STOP_BYTE;
    return pos;
}

/**
 * \brief           Single function to define steps between packet states
 *
 * \param           pkt: Packet handle
 */
static void
prv_go_to_next_packet_rx_state(lwpkt_t* pkt) {
    lwpkt_state_t next_state = LWPKT_STATE_END;
    switch (pkt->m.state) {
        /*
         * Start, addressing, flags and command are all optional
         * and all of them are in a sequence.
         *
         * If one of them is disabled, we can simply use a fall-through mode
         * and check for a next state to move to, if that state is enabled.
         *
         * This is very valid C syntax
         *
         * From start state, we can go to:
         *
         * 1. addressing, if addressing is enabled
         * 2. flags management
         * 2. command, if it is enabled
         * 4. Final option is to go directly to packet length check
         */
        case LWPKT_STATE_START: {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_ADDR, LWPKT_FLAG_USE_ADDR)) {
                next_state = LWPKT_STATE_FROM;
                break;
            }
            /* Go to next step if address isn't enabled */
        } /* fallthrough */
        case LWPKT_STATE_TO: {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_FLAGS, LWPKT_FLAG_USE_FLAGS)) {
                next_state = LWPKT_STATE_FLAGS;
                break;
            }
            /* Go to next step if flags aren't enabled */
        } /* fallthrough */
        case LWPKT_STATE_FLAGS: {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CMD, LWPKT_FLAG_USE_CMD)) {
                next_state = LWPKT_STATE_CMD;
                break;
            }
            /* Go to next step if command isn't enabled */
        } /* fallthrough */
        case LWPKT_STATE_CMD: {
            next_state = LWPKT_STATE_LEN;
            break;
        }
        case LWPKT_STATE_LEN: {
            /*
             * If data length is zero, skip data part
             *
             * 1. Go to DATA if len != 0
             * 2. Go to CRC if enabled
             * 3. Go to STOP check
             */
            if (pkt->m.len > 0) {
                next_state = LWPKT_STATE_DATA;
                break;
            }
        } /* fallthrough */
        case LWPKT_STATE_DATA: {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
                next_state = LWPKT_STATE_CRC;
                break;
            }
            /* Go to next step if CRC isn't enabled */
        } /* fallthrough */
        case LWPKT_STATE_CRC: {
            next_state = LWPKT_STATE_STOP;
            break;
        }
        case LWPKT_STATE_STOP: {
            next_state = LWPKT_STATE_START;
            break;
        }
        case LWPKT_STATE_FROM: {
            /* Step between FROM and TO, always in a sequence */
            /* There is no other way but to handle second part of addressing */
            next_state = LWPKT_STATE_TO;
            break;
        }
        default: {
        }
    }
    if (next_state != LWPKT_STATE_END) {
        prv_pkt_set_state(pkt, next_state);
    }
}

/**
 * \brief           Initialize packet instance and set device address
 *
 *                  Either ringbuffer may be `NULL` when the instance does not need it:
 *                   - `tx_rb` is only used by \ref lwpkt_write. Set it to `NULL` when packets
 *                     are only built with \ref lwpkt_write_inplace
 *                   - `rx_rb` is only used by \ref lwpkt_read and \ref lwpkt_process.
 *                     Set it to `NULL` for a transmit-only instance
 *
 * \param[in]       pkt: Packet instance
 * \param[in]       tx_rb: TX LwRB instance for data write, `NULL` if not used
 * \param[in]       rx_rb: RX LwRB instance for data read, `NULL` if not used
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_init(lwpkt_t* pkt, lwrb_t* tx_rb, lwrb_t* rx_rb) {
    if (pkt == NULL) {
        return lwpktERR;
    }

    LWPKT_MEMSET(pkt, 0x00, sizeof(*pkt));
    prv_pkt_reset(pkt);

    pkt->tx_rb = tx_rb;
    pkt->rx_rb = rx_rb;
    pkt->flags = ~0; /* By default enable all dynamically enabled features */

    return lwpktOK;
}

#if LWPKT_CFG_USE_ADDR || __DOXYGEN__

/**
 * \brief           Set device address for packet instance
 * \param[in]       pkt: Packet instance
 * \param[in]       addr: New device address
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_set_addr(lwpkt_t* pkt, lwpkt_addr_t addr) {
    if (pkt == NULL) {
        return lwpktERR;
    }
    pkt->addr = addr;

    return lwpktOK;
}

#endif /* LWPKT_CFG_USE_ADDR || __DOXYGEN__ */

/**
 * \brief           Read raw data from RX ring buffer, parse the characters
 *                  and try to construct the receive packet
 *
 * \note            This is the raw implementation, and does not take into account potential
 *                  data desynchronization or data loss at the transmission layer.
 *
 *                  Use \ref lwpkt_process function instead
 *
 * \param[in]       pkt: Packet instance
 * \return          \ref lwpktVALID when packet valid, \ref lwpktERR when the instance
 *                      has no RX ringbuffer, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_read(lwpkt_t* pkt) {
    lwpktr_t res = lwpktOK;
    uint8_t rx_byte, data_read = 0;

    if (pkt == NULL || pkt->rx_rb == NULL) {
        return lwpktERR;
    }

    SEND_EVT(pkt, LWPKT_EVT_PRE_READ);

    /*
     * Process bytes from RX ringbuffer, one byte per state machine step.
     * Only the DATA state takes more: the whole payload as far as available.
     */
    while (lwrb_read(pkt->rx_rb, &rx_byte, 1) == 1) {
        data_read = 1;
        switch (pkt->m.state) {
            case LWPKT_STATE_START: {
                if (rx_byte == LWPKT_START_BYTE) {
                    prv_pkt_reset(pkt); /* Reset instance and make it ready for receiving */
                    INIT_CRC(pkt, &pkt->m.crc);
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#if LWPKT_CFG_USE_ADDR
            case LWPKT_STATE_FROM: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &rx_byte, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
                    pkt->m.from |= (uint32_t)(rx_byte & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((rx_byte & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_ADDR_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.from = rx_byte;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
            case LWPKT_STATE_TO: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &rx_byte, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
                    pkt->m.to |= (uint32_t)(rx_byte & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((rx_byte & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_ADDR_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.to = rx_byte;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
            case LWPKT_STATE_FLAGS: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &rx_byte, 1U);

                pkt->m.flags |= (uint32_t)(rx_byte & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                if ((rx_byte & LWPKT_MSB_BIT) == 0) {
                    prv_go_to_next_packet_rx_state(pkt);
                } else if (pkt->m.index >= LWPKT_FLAGS_MAX_ENC_BYTES) {
                    /* Too many continuation bytes */
                    prv_pkt_reset(pkt);
                    res = lwpktERR;
                    goto retpre;
                }
                break;
            }
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
            case LWPKT_STATE_CMD: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &rx_byte, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
                    pkt->m.cmd |= (uint32_t)(rx_byte & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((rx_byte & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_CMD_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.cmd = rx_byte;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#endif /* LWPKT_CFG_USE_CMD */
            case LWPKT_STATE_LEN: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &rx_byte, 1U);

                pkt->m.len |= (uint32_t)(rx_byte & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                if ((rx_byte & LWPKT_MSB_BIT) == 0) {
                    /* Last length byte received - final value must still fit the data buffer */
                    if (pkt->m.len > sizeof(pkt->data)) {
                        prv_pkt_reset(pkt);
                        res = lwpktERRMEM;
                        goto retpre;
                    }
                    prv_go_to_next_packet_rx_state(pkt);
                } else if (pkt->m.index >= LWPKT_LEN_MAX_ENC_BYTES) {
                    /* Too many continuation bytes */
                    prv_pkt_reset(pkt);
                    res = lwpktERRMEM;
                    goto retpre;
                }
                break;
            }
            case LWPKT_STATE_DATA: {
                if (pkt->m.index < sizeof(pkt->data)) {
                    size_t chunk_start = pkt->m.index;

                    /* Store the byte already read, then the rest of the payload directly, as much as is available */
                    pkt->data[pkt->m.index++] = rx_byte;
                    pkt->m.index += lwrb_read(pkt->rx_rb, &pkt->data[pkt->m.index], pkt->m.len - pkt->m.index);
                    ADD_IN_TO_CRC(pkt, &pkt->m.crc, &pkt->data[chunk_start], pkt->m.index - chunk_start);
                    if (pkt->m.index == pkt->m.len) {
                        prv_go_to_next_packet_rx_state(pkt);
                    }
                } else {
                    prv_pkt_reset(pkt);
                    res = lwpktERRMEM;
                    goto retpre;
                }
                break;
            }
#if LWPKT_CFG_USE_CRC
            case LWPKT_STATE_CRC: {
                if (pkt->m.index < CRC_DATA_LEN(pkt)) {
                    pkt->m.crc_data |= (uint32_t)rx_byte << (8U * pkt->m.index);
                    ++pkt->m.index;
                }

                /* Check if we received all CRC bytes */
                if (pkt->m.index == CRC_DATA_LEN(pkt)) {
                    uint32_t crc = prv_crc_finish(pkt, &pkt->m.crc);

                    /* Check if calculated CRC matches the received data */
                    if (crc == pkt->m.crc_data) {
                        prv_pkt_set_state(pkt, LWPKT_STATE_STOP);
                    } else {
                        prv_pkt_reset(pkt);
                        res = lwpktERRCRC;
                        goto retpre;
                    }
                }
                break;
            }
#endif /* LWPKT_CFG_USE_CRC */
            case LWPKT_STATE_STOP: {
                prv_go_to_next_packet_rx_state(pkt);
                if (rx_byte == LWPKT_STOP_BYTE) {
                    res = lwpktVALID; /* Packet fully valid, take data from it */
                    goto retpre;
                } else {
                    res = lwpktERRSTOP; /* Packet is missing STOP byte! */
                    goto retpre;
                }
            }
            default: {
                prv_pkt_reset(pkt);
                res = lwpktERR; /* Hard error */
                goto retpre;
            }
        }
    }
    res = (pkt->m.state == LWPKT_STATE_START) ? lwpktWAITDATA : lwpktINPROG;
retpre:
    SEND_EVT(pkt, LWPKT_EVT_POST_READ);
    if (data_read) {
        SEND_EVT(pkt, LWPKT_EVT_READ); /* Send read event */
    }
    return res;
}

/**
 * \brief           Process packet RX data and check for timeouts,
 *                  which may occur of there is no receive data for up to maximum time.
 *
 * \note            This function shall be called periodically,
 *                  at least once per every \ref LWPKT_CFG_PROCESS_INPROG_TIMEOUT milliseconds,
 *                  to properly handle delays and timeouts in the application
 *
 * \param[in]       pkt: Packet instance
 * \param[in]       time: Current time in units of milliseconds
 * \return          \ref lwpktOK if processing OK, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_process(lwpkt_t* pkt, uint32_t time) {
    lwpktr_t pktres = lwpktERR;

    if (pkt == NULL) {
        return pktres;
    }

    /* Packet protocol data read */
    pktres = lwpkt_read(pkt);
    if (pktres == lwpktVALID) {
        pkt->last_rx_time = time;
        SEND_EVT(pkt, LWPKT_EVT_PKT);
    } else if (pktres == lwpktINPROG) {
        if ((time - pkt->last_rx_time) >= LWPKT_CFG_PROCESS_INPROG_TIMEOUT) {
            lwpkt_reset(pkt);
            pkt->last_rx_time = time;
            SEND_EVT(pkt, LWPKT_EVT_TIMEOUT);
        }
    } else {
        pkt->last_rx_time = time;
    }
    return pktres;
}

/**
 * \brief           Write packet data to TX ringbuffer
 * \param[in]       pkt: Packet instance
 * \param[in]       to: End device address
 * \param[in]       flags: Custom flags
 * \param[in]       cmd: Packet command
 * \param[in]       data: Pointer to input data. Set to `NULL` if not used
 * \param[in]       len: Length of input data. Must be set to `0` if `data == NULL`
 * \return          \ref lwpktOK on success, \ref lwpktERR when the instance has no TX ringbuffer,
 *                      member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_write(lwpkt_t* pkt,
#if LWPKT_CFG_USE_ADDR || __DOXYGEN__
            lwpkt_addr_t to,
#endif /* LWPKT_CFG_USE_ADDR || __DOXYGEN__ */
#if LWPKT_CFG_USE_FLAGS || __DOXYGEN__
            uint32_t flags,
#endif /* LWPKT_CFG_USE_FLAGS || __DOXYGEN__ */
#if LWPKT_CFG_USE_CMD || __DOXYGEN__
            uint32_t cmd,
#endif /* LWPKT_CFG_USE_CMD || __DOXYGEN__ */
            const void* data, size_t len) {
    prv_hdr_fields_t fields = {0};
    uint8_t hdr[LWPKT_HDR_MAX_LEN], ftr[LWPKT_FTR_MAX_LEN];
    size_t hdr_len, ftr_len;
    lwpktr_t res = lwpktOK;

    if (pkt == NULL || pkt->tx_rb == NULL) {
        return lwpktERR;
    }

    SEND_EVT(pkt, LWPKT_EVT_PRE_WRITE);

    if (data == NULL && len > 0) {
        res = lwpktERR;
        goto fast_return;
    }

#if LWPKT_CFG_USE_ADDR
    fields.from = pkt->addr;
    fields.to = to;
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
    fields.flags = flags;
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
    fields.cmd = cmd;
#endif /* LWPKT_CFG_USE_CMD */
    fields.len = len;

    /* The whole packet must fit, a partial packet is never written */
    prv_calc_hdr_ftr_len(pkt, &fields, &hdr_len, &ftr_len);
    if (lwrb_get_free(pkt->tx_rb) < (hdr_len + len + ftr_len)) {
        res = lwpktERRMEM;
        goto fast_return;
    }

    /* Build header in the header and footer in the footer */
    prv_build_header(pkt, &fields, hdr);
    prv_build_footer(pkt, hdr, hdr_len, data, len, ftr);

    /* Write all data to the buffer now */
    lwrb_write(pkt->tx_rb, hdr, hdr_len);
    if (len > 0) {
        lwrb_write(pkt->tx_rb, data, len);
    }
    lwrb_write(pkt->tx_rb, ftr, ftr_len);

fast_return:
    /* Final step to notify app */
    SEND_EVT(pkt, LWPKT_EVT_POST_WRITE); /* Release write event */
    if (res == lwpktOK) {
        SEND_EVT(pkt, LWPKT_EVT_WRITE); /* Send write event */
    }
    return res;
}

/**
 * \brief           Build a complete packet around data that is already in the user buffer,
 *                  without copying the data
 *
 *                  Header is written directly in front of `data`, footer directly after it:
 *
 *                      [ ... headroom ... | header | data (len) | footer | ... tailroom ... ]
 *                                         ^ out_ptr
 *                                         |<-------------- out_len -------------->|
 *
 *                  Nothing is written to the TX ringbuffer and no events are sent:
 *                  sending the packet, and any locking around it, is up to the application.
 *
 *                  Use \ref lwpkt_get_max_header_size and \ref lwpkt_get_max_footer_size
 *                  to size the headroom and tailroom.
 *
 * \param[in]       pkt: Packet instance, provides the enabled features and the "from" address
 * \param[in]       to: End device address
 * \param[in]       flags: Custom flags
 * \param[in]       cmd: Packet command
 * \param[in,out]   data: Payload, inside a buffer with `headroom_before` bytes in front of it
 *                      and `tailroom_after` bytes after `data + len`. Must not be `NULL`, even if `len == 0`
 * \param[in]       len: Payload length
 * \param[in]       headroom_before: Bytes available in front of `data`
 * \param[in]       tailroom_after: Bytes available after `data + len`
 * \param[out]      out_ptr: Set to the first byte of the packet, `NULL` on failure
 * \param[out]      out_len: Set to the packet length, `0` on failure
 * \return          \ref lwpktOK on success, \ref lwpktERRMEM when headroom or tailroom is too small,
 *                      \ref lwpktERR on invalid parameters
 */
lwpktr_t
lwpkt_write_inplace(const lwpkt_t* pkt,
#if LWPKT_CFG_USE_ADDR || __DOXYGEN__
                    lwpkt_addr_t to,
#endif /* LWPKT_CFG_USE_ADDR || __DOXYGEN__ */
#if LWPKT_CFG_USE_FLAGS || __DOXYGEN__
                    uint32_t flags,
#endif /* LWPKT_CFG_USE_FLAGS || __DOXYGEN__ */
#if LWPKT_CFG_USE_CMD || __DOXYGEN__
                    uint32_t cmd,
#endif /* LWPKT_CFG_USE_CMD || __DOXYGEN__ */
                    uint8_t* data, size_t len, size_t headroom_before, size_t tailroom_after, uint8_t** out_ptr,
                    size_t* out_len) {
    prv_hdr_fields_t fields = {0};
    size_t hdr_len, ftr_len;
    uint8_t* hdr;

    if (out_ptr != NULL) {
        *out_ptr = NULL;
    }
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (pkt == NULL || data == NULL || out_ptr == NULL || out_len == NULL) {
        return lwpktERR;
    }

#if LWPKT_CFG_USE_ADDR
    fields.from = pkt->addr;
    fields.to = to;
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
    fields.flags = flags;
#endif /* LWPKT_CFG_USE_FLAGS */
#if LWPKT_CFG_USE_CMD
    fields.cmd = cmd;
#endif /* LWPKT_CFG_USE_CMD */
    fields.len = len;

    prv_calc_hdr_ftr_len(pkt, &fields, &hdr_len, &ftr_len);
    if (hdr_len > headroom_before || ftr_len > tailroom_after) {
        return lwpktERRMEM;
    }

    hdr = data - hdr_len;
    prv_build_header(pkt, &fields, hdr);
    prv_build_footer(pkt, hdr, hdr_len, data, len, &data[len]);

    *out_ptr = hdr;
    *out_len = hdr_len + len + ftr_len;
    return lwpktOK;
}

/**
 * \brief           Calculate the largest header and footer the instance can produce,
 *                  with its currently enabled features
 * \param[in]       pkt: Packet instance
 * \param[out]      hdr_len: Largest header length
 * \param[out]      ftr_len: Largest footer length
 */
static void
prv_calc_max_hdr_ftr_len(const lwpkt_t* pkt, size_t* hdr_len, size_t* ftr_len) {
    /* Largest value of every field gives the longest encoding */
    const prv_hdr_fields_t fields = {
        .from = 0xFFFFFFFFUL,
        .to = 0xFFFFFFFFUL,
        .flags = 0xFFFFFFFFUL,
        .cmd = 0xFFFFFFFFUL,
        .len = LWPKT_CFG_MAX_DATA_LEN,
    };
    prv_calc_hdr_ftr_len(pkt, &fields, hdr_len, ftr_len);
}

/**
 * \brief           Get the largest header a packet can have with the currently enabled features.
 *
 *                  Use it as headroom for \ref lwpkt_write_inplace.
 *                  The result depends on the instance: dynamically disabled features take no room.
 *
 * \param[in]       pkt: Packet instance
 * \return          Largest header length in bytes, `0` if `pkt` is `NULL`
 */
size_t
lwpkt_get_max_header_size(const lwpkt_t* pkt) {
    size_t hdr_len, ftr_len;

    if (pkt == NULL) {
        return 0;
    }
    prv_calc_max_hdr_ftr_len(pkt, &hdr_len, &ftr_len);
    return hdr_len;
}

/**
 * \brief           Get the largest footer a packet can have with the currently enabled features.
 *
 *                  Use it as tailroom for \ref lwpkt_write_inplace.
 *                  The result depends on the instance: dynamically disabled features take no room.
 *
 * \param[in]       pkt: Packet instance
 * \return          Largest footer length in bytes, `0` if `pkt` is `NULL`
 */
size_t
lwpkt_get_max_footer_size(const lwpkt_t* pkt) {
    size_t hdr_len, ftr_len;

    if (pkt == NULL) {
        return 0;
    }
    prv_calc_max_hdr_ftr_len(pkt, &hdr_len, &ftr_len);
    return ftr_len;
}

/**
 * \brief           Reset packet state
 * \param[in]       pkt: Packet instance
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_reset(lwpkt_t* pkt) {
    if (pkt == NULL) {
        return lwpktERR;
    }
    prv_pkt_reset(pkt);
    return lwpktOK;
}

#if LWPKT_CFG_USE_EVT || __DOXYGEN__

/**
 * \brief           Set event function for packet events
 * \param[in]       pkt: Packet structure
 * \param[in]       evt_fn: Function pointer for events
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_set_evt_fn(lwpkt_t* pkt, lwpkt_evt_fn evt_fn) {
    if (pkt == NULL) {
        return lwpktERR;
    }
    pkt->evt_fn = evt_fn;

    return lwpktOK;
}

#endif /* LWPKT_CFG_USE_EVT || __DOXYGEN__ */

#if LWPKT_CFG_USE_CRC == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Set CRC mode enabled.
 *
 * \note            This function is only available, if \ref LWPKT_CFG_USE_CRC is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_crc_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_USE_CRC;
        } else {
            pkt->flags &= ~LWPKT_FLAG_USE_CRC;
        }
    }
}

#endif /* LWPKT_CFG_USE_CRC == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_CRC32 == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable extended addressing in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_CRC32 is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_crc32_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_CRC32;
        } else {
            pkt->flags &= ~LWPKT_FLAG_CRC32;
        }
    }
}

#endif /* LWPKT_CFG_CRC32 == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_USE_ADDR == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable addressing in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_USE_ADDR is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_addr_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_USE_ADDR;
        } else {
            pkt->flags &= ~LWPKT_FLAG_USE_ADDR;
        }
    }
}

#endif /* LWPKT_CFG_USE_ADDR == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_ADDR_EXTENDED == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable extended addressing in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_ADDR_EXTENDED is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_addr_extended_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_ADDR_EXTENDED;
        } else {
            pkt->flags &= ~LWPKT_FLAG_ADDR_EXTENDED;
        }
    }
}

#endif /* LWPKT_CFG_ADDR_EXTENDED == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_USE_CMD == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable CMD mode in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_USE_CMD is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_cmd_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_USE_CMD;
        } else {
            pkt->flags &= ~LWPKT_FLAG_USE_CMD;
        }
    }
}

#endif /* LWPKT_CFG_USE_CMD == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_CMD_EXTENDED == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable extended addressing in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_CMD_EXTENDED is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_cmd_extended_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_CMD_EXTENDED;
        } else {
            pkt->flags &= ~LWPKT_FLAG_CMD_EXTENDED;
        }
    }
}

#endif /* LWPKT_CFG_CMD_EXTENDED == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

#if LWPKT_CFG_USE_FLAGS == LWPKT_ON_DYNAMIC || __DOXYGEN__

/**
 * \brief           Enable FLAGS mode in the packet
 *
 * \note            This function is only available, if \ref LWPKT_CFG_USE_FLAGS is `2`
 * \param           pkt: LwPKT instance
 * \param           enable: `1` to enable, `0` otherwise
 */
void
lwpkt_set_flags_enabled(lwpkt_t* pkt, uint8_t enable) {
    if (pkt != NULL) {
        if (enable) {
            pkt->flags |= LWPKT_FLAG_USE_FLAGS;
        } else {
            pkt->flags &= ~LWPKT_FLAG_USE_FLAGS;
        }
    }
}

#endif /* LWPKT_CFG_USE_FLAGS == LWPKT_ON_DYNAMIC || __DOXYGEN__ */

/**
 * \brief           Set custom argument, that can be retrieved in the event function
 * \param[in]       pkt: Packet instance
 * \param[in]       arg: Custom user argument
 */
void
lwpkt_set_arg(lwpkt_t* pkt, void* arg) {
    if (pkt != NULL) {
        pkt->arg = arg;
    }
}

/**
 * \brief           Get custom argument, previously set with \ref lwpkt_set_arg
 * \param[in]       pkt: Packet instance
 * \return          User argument, previously set with \ref lwpkt_set_arg
 */
void*
lwpkt_get_arg(lwpkt_t* pkt) {
    return pkt != NULL ? pkt->arg : NULL;
}
