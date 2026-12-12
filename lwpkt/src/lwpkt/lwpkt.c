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

#define LWPKT_IS_VALID(pkt)  ((pkt) != NULL)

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

#if LWPKT_CFG_USE_CRC
#define INIT_CRC(pkt, crc) prv_crc_init((pkt), (crc))
#define WRITE_AND_ADD_IN_TO_CRC(pkt, crc, data, len)                                                                   \
    do {                                                                                                               \
        lwrb_write((pkt)->tx_rb, (data), (len));                                                                       \
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {                           \
            prv_crc_in((pkt), (crc), (data), (len));                                                                   \
        }                                                                                                              \
    } while (0)
#define ADD_IN_TO_CRC(pkt, crc, val, len)                                                                              \
    do {                                                                                                               \
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {                           \
            prv_crc_in((pkt), (crc), (val), (len));                                                                    \
        }                                                                                                              \
    } while (0)
#define CRC_DATA_LEN(pkt) (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32) ? 4 : 1)
#define WRITE_BYTES_VAR_ENCODED(pkt, var_num, crc_obj) prv_write_bytes_var_encoded((pkt), (var_num), (crc_obj))
#else /* LWPKT_CFG_USE_CRC */
#define INIT_CRC(pkt, crc)
#define WRITE_AND_ADD_IN_TO_CRC(pkt, crc, data, len)                                                                   \
    do {                                                                                                               \
        lwrb_write((pkt)->tx_rb, (data), (len));                                                                       \
    } while (0)
#define ADD_IN_TO_CRC(pkt, crc, val, len)
#define WRITE_BYTES_VAR_ENCODED(pkt, var_num, crc_obj) prv_write_bytes_var_encoded((pkt), (var_num))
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
 * \param           pkt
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
prv_crc_in(lwpkt_t* pkt, lwpkt_crc_t* crcobj, const void* inp, const size_t len) {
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
prv_crc_finish(lwpkt_t* pkt, lwpkt_crc_t* crcobj) {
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
prv_crc_init(lwpkt_t* pkt, lwpkt_crc_t* crcobj) {
    (void)pkt;
    LWPKT_MEMSET(crcobj, 0x00, sizeof(*crcobj));

    /* Set default value */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CRC32, LWPKT_FLAG_CRC32)) {
        crcobj->crc = 0xFFFFFFFFUL;
    }
}

#endif /* LWPKT_CFG_USE_CRC */

/**
 * \brief           Write data to the output stream, with variable length array
 *
 *                  The parameters are different according to the CRC enabled/disabled status
 *
 * \param           pkt: Packet object
 * \param           var_num: Number to encode
 * \param           crc: CRC object
 * \return          Number of bytes used to encode the number
 */
static uint8_t
prv_write_bytes_var_encoded(lwpkt_t* pkt, uint32_t var_num
#if LWPKT_CFG_USE_CRC
                            ,
                            lwpkt_crc_t* crc
#endif /* LWPKT_CFG_USE_CRC */
) {
    uint8_t cnt = 0;
    do {
        uint8_t byt = (var_num & LWPKT_7LSB_BITS_MASK) | (var_num > LWPKT_7LSB_BITS_MASK ? LWPKT_MSB_BIT : 0);
        WRITE_AND_ADD_IN_TO_CRC(pkt, crc, &byt, 1);
        var_num >>= (uint8_t)7U;
        ++cnt;
    } while (var_num > 0);
    return cnt;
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
 * \param[in]       pkt: Packet instance
 * \param[in]       tx_rb: TX LwRB instance for data write
 * \param[in]       rx_rb: RX LwRB instance for data read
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
    if (!LWPKT_IS_VALID(pkt)) {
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
 * \return          \ref lwpktVALID when packet valid, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_read(lwpkt_t* pkt) {
    lwpktr_t res = lwpktOK;
    uint8_t b, e = 0;

    if (!LWPKT_IS_VALID(pkt)) {
        return lwpktERR;
    }

    SEND_EVT(pkt, LWPKT_EVT_PRE_READ);

    /* Process bytes from RX ringbuffer */
    /* Read byte by byte and go through state machine */
    while (lwrb_read(pkt->rx_rb, &b, 1) == 1) {
        e = 1;
        switch (pkt->m.state) {
            case LWPKT_STATE_START: {
                if (b == LWPKT_START_BYTE) {
                    prv_pkt_reset(pkt); /* Reset instance and make it ready for receiving */
                    INIT_CRC(pkt, &pkt->m.crc);
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#if LWPKT_CFG_USE_ADDR
            case LWPKT_STATE_FROM: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
                    pkt->m.from |= (uint32_t)(b & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((b & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_ADDR_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.from = b;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
            case LWPKT_STATE_TO: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
                    pkt->m.to |= (uint32_t)(b & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((b & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_ADDR_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.to = b;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#endif /* LWPKT_CFG_USE_ADDR */
#if LWPKT_CFG_USE_FLAGS
            case LWPKT_STATE_FLAGS: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1U);

                pkt->m.flags |= (uint32_t)(b & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                if ((b & LWPKT_MSB_BIT) == 0) {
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
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1);

                if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
                    pkt->m.cmd |= (uint32_t)(b & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                    if ((b & LWPKT_MSB_BIT) == 0x00) {
                        prv_go_to_next_packet_rx_state(pkt);
                    } else if (pkt->m.index >= LWPKT_CMD_MAX_ENC_BYTES) {
                        /* Too many continuation bytes */
                        prv_pkt_reset(pkt);
                        res = lwpktERR;
                        goto retpre;
                    }
                } else {
                    pkt->m.cmd = b;
                    prv_go_to_next_packet_rx_state(pkt);
                }
                break;
            }
#endif /* LWPKT_CFG_USE_CMD */
            case LWPKT_STATE_LEN: {
                ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1U);

                pkt->m.len |= (uint32_t)(b & LWPKT_7LSB_BITS_MASK) << ((size_t)7U * (size_t)pkt->m.index++);
                if ((b & LWPKT_MSB_BIT) == 0) {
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
                    pkt->data[pkt->m.index++] = b;
                    ADD_IN_TO_CRC(pkt, &pkt->m.crc, &b, 1U);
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
                    pkt->m.crc_data |= (uint32_t)b << (8U * pkt->m.index);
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
                if (b == LWPKT_STOP_BYTE) {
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
    if (e) {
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
 * \param[in]       cmd: Packet command
 * \param[in]       data: Pointer to input data. Set to `NULL` if not used
 * \param[in]       len: Length of input data. Must be set to `0` if `data == NULL`
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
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
    lwpktr_t res = lwpktOK;
#if LWPKT_CFG_USE_CRC
    lwpkt_crc_t crc;
#endif /* LWPKT_CFG_USE_CRC */
    size_t org_len = len;
    uint8_t b;

    if (!LWPKT_IS_VALID(pkt)) {
        return lwpktERR;
    }

    SEND_EVT(pkt, LWPKT_EVT_PRE_WRITE);

    if (data == NULL && len > 0) {
        res = lwpktERR;
        goto fast_return;
    } else {
        /* Check for required memory for packet */
        size_t min_mem = 2U;

#if LWPKT_CFG_USE_ADDR
        /* Addresses */
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_ADDR, LWPKT_FLAG_USE_ADDR)) {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
                min_mem += prv_calc_num_bytes_for_len(pkt->addr);
                min_mem += prv_calc_num_bytes_for_len(to);
            } else {
                min_mem += 2U; /* Static configuration */
            }
        }
#endif /* LWPKT_CFG_USE_ADDR */

#if LWPKT_CFG_USE_FLAGS
        /* Flags */
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_FLAGS, LWPKT_FLAG_USE_FLAGS)) {
            min_mem += prv_calc_num_bytes_for_len(flags);
        }
#endif /* LWPKT_CFG_USE_FLAGS */

#if LWPKT_CFG_USE_CMD
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CMD, LWPKT_FLAG_USE_CMD)) {
            if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
                min_mem += prv_calc_num_bytes_for_len(cmd);
            } else {
                ++min_mem; /* Static configuration */
            }
        }
#endif /* LWPKT_CFG_USE_FLAGS */

        /* Encode data length number + add actual data space requirement */
        min_mem += prv_calc_num_bytes_for_len(len);
        min_mem += len; /* Data length */

#if LWPKT_CFG_USE_CRC
        /* CRC part */
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
            min_mem += CRC_DATA_LEN(pkt);
        }
#endif /* LWPKT_CFG_USE_CRC */

        /* Verify enough memory */
        if (lwrb_get_free(pkt->tx_rb) < min_mem) {
            res = lwpktERRMEM;
            goto fast_return;
        }
    }

#if LWPKT_CFG_USE_CRC
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
        prv_crc_init(pkt, &crc);
    }
#endif /* LWPKT_CFG_USE_CRC */

    /* Start byte */
    b = LWPKT_START_BYTE;
    lwrb_write(pkt->tx_rb, &b, 1U);

#if LWPKT_CFG_USE_ADDR
    /* Add addresses */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_ADDR, LWPKT_FLAG_USE_ADDR)) {
        if (0) {
#if LWPKT_CFG_ADDR_EXTENDED
        } else if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_ADDR_EXTENDED, LWPKT_FLAG_ADDR_EXTENDED)) {
            WRITE_BYTES_VAR_ENCODED(pkt, pkt->addr, &crc);
            WRITE_BYTES_VAR_ENCODED(pkt, to, &crc);
#endif /* !LWPKT_CFG_ADDR_EXTENDED */
        } else {
            WRITE_AND_ADD_IN_TO_CRC(pkt, &crc, &pkt->addr, 1);
            WRITE_AND_ADD_IN_TO_CRC(pkt, &crc, &to, 1);
        }
    }
#endif /* LWPKT_CFG_USE_ADDR */

#if LWPKT_CFG_USE_FLAGS
    /* Flags part */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_FLAGS, LWPKT_FLAG_USE_FLAGS)) {
        WRITE_BYTES_VAR_ENCODED(pkt, flags, &crc);
    }
#endif

#if LWPKT_CFG_USE_CMD
    /* CMD byte */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CMD, LWPKT_FLAG_USE_CMD)) {
        if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_CMD_EXTENDED, LWPKT_FLAG_CMD_EXTENDED)) {
            WRITE_BYTES_VAR_ENCODED(pkt, cmd, &crc);
        } else {
            WRITE_AND_ADD_IN_TO_CRC(pkt, &crc, &cmd, 1);
        }
    }
#endif /* LWPKT_CFG_USE_CMD */

    /* Length bytes */
    WRITE_BYTES_VAR_ENCODED(pkt, len, &crc);

    /* Data bytes, but only if length more than 0 */
    if (org_len > 0) {
        WRITE_AND_ADD_IN_TO_CRC(pkt, &crc, data, org_len);
    }

#if LWPKT_CFG_USE_CRC
    /* CRC byte */
    if (CHECK_FEATURE_CONFIG_MODE_ENABLED(pkt, LWPKT_CFG_USE_CRC, LWPKT_FLAG_USE_CRC)) {
        uint32_t crc_data = prv_crc_finish(pkt, &crc);
        for (size_t idx = 0; idx < CRC_DATA_LEN(pkt); ++idx, crc_data >>= 8UL) {
            uint8_t byt = crc_data & 0xFFUL;
            lwrb_write(pkt->tx_rb, &byt, 1);
        }
    }
#endif /* LWPKT_CFG_USE_CRC */

    /* Stop byte */
    b = LWPKT_STOP_BYTE;
    lwrb_write(pkt->tx_rb, &b, 1U);

fast_return:
    /* Final step to notify app */
    SEND_EVT(pkt, LWPKT_EVT_POST_WRITE); /* Release write event */
    if (res == lwpktOK) {
        SEND_EVT(pkt, LWPKT_EVT_WRITE); /* Send write event */
    }
    return res;
}

/**
 * \brief           Reset packet state
 * \param[in]       pkt: Packet instance
 * \return          \ref lwpktOK on success, member of \ref lwpktr_t otherwise
 */
lwpktr_t
lwpkt_reset(lwpkt_t* pkt) {
    if (!LWPKT_IS_VALID(pkt)) {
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
    if (!LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
    if (LWPKT_IS_VALID(pkt)) {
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
