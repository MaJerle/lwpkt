.. _um:

User manual
===========

LwPKT protocol library is a simple state-machine parser and raw data generator
to allow `2` or more devices in a network to communicate in a structure way.

It is perfectly suitable for communication in embedded systems, suchs as `RS-485`, where multiple
devices could be easily connected to one big network.

LwPKT library uses well known and easy implementation of `LwRB <https://github.com/MaJerle/lwpkt>`_ library
for data read and data write. It expects `2` different buffer instances, one for TX events, second for RX events.

Parser is a simple state machine that reads and processes every received character from read buffer.
When application wants to transmit data, LwPKT library generates raw data and writes them to TX buffer.

Combination of both gives embedded applications freedom to implement communication protocols for TX and RX.

Packet structure
****************

Packet structure consists of several fields, where some are optional and some are mandatory.

.. figure:: ../static/images/packet-structure.svg
    :align: center
    :alt: Full features structure format

    Full features structure format

* ``START``: Byte with fixed value to represent start of packet
* ``FROM``: Byte(s) from where this packet is coming from. Optional field, can be disabled with :c:macro:`LWPKT_CFG_USE_ADDR`.

    * When more than ``256`` devices are on the bus, field can be extended to the variable length encoding with :c:macro:`LWPKT_CFG_ADDR_EXTENDED`

* ``TO``: Byte(s) to where this packet is targeting. Optional field, can be disabled with :c:macro:`LWPKT_CFG_USE_ADDR`.

    * When more than ``256`` devices are on the bus, field can be extended to the variable length encoding with :c:macro:`LWPKT_CFG_ADDR_EXTENDED`

* ``FLAGS``: Variable length (unsigned 32-bit max) field for optional user flags. Optional field, can be disabled with :c:macro:`LWPKT_CFG_USE_FLAGS`
* ``CMD``: Byte with optional command field to better align with multiple packets. Optional field, can be disabled with :c:macro:`LWPKT_CFG_USE_CMD`.

    * When more than ``256`` different commands are being used, field can be extended to the variable length encoding with :c:macro:`LWPKT_CFG_CMD_EXTENDED`

* ``LEN``: Length of *data* part field. This is variable multi-byte length to support data length ``>= 256`` bytes. Always present, even if *data length* is set to ``0`` 
* ``DATA``: Optional data field. Number of bytes is as in ``LEN`` field. Not part of the packet when ``LEN`` field is set to ``0``
* ``CRC``: 8-bit CRC of all enabled fields except *START* and *STOP* bytes. Optional field, can be disabled with :c:macro:`LWPKT_CFG_USE_CRC`
* ``STOP``: Byte with fixed value to represent stop of packet

.. tip::
    If only ``2`` devices are communicating and are in the network, consider disabling :c:macro:`LWPKT_CFG_USE_ADDR` to improve
    data bandwidth and remove unnecessary packet overhead

Data input output
*****************

LwPKT library only reads and writes to ``2`` ringbuffers used for read and write operations.
It is up to application to implement how buffers are actually later written for read operation and sent out on the network for write operation.

.. warning::
    LwPKT is platform independant and requires final application to actually take care of data being read/written from/to ringbuffers and
    transferred further over the network

Variable data length
********************

Some fields implement variable data length feature, to optimize data transfer length.
Fields with variable length implementation are:

* ``LEN`` field, which is always present in the packet and is always variable length encoded
* ``FROM`` and ``TO`` fields when :c:macro:`LWPKT_CFG_ADDR_EXTENDED` feature is enabled
* ``FLAGS`` field when :c:macro:`LWPKT_CFG_USE_FLAGS` feature is enabled
* ``CMD`` field when :c:macro:`LWPKT_CFG_CMD_EXTENDED` feature is enabled

Variable data length is a feature that uses minimum number of bytes to transfer the data.
It uses ``7 LSB bits`` per byte for actual data, and ``MSB`` bit to indicate if there are more bytes coming after.

For example, values between ``0x00 - 0x7F`` are encoded within single byte, while values between ``0x80 - 0xFF`` require ``2`` bytes for transfer.

.. note ::
    To transfer ``32-bit`` variable, minimum ``1-byte`` and maximum ``5-bytes`` are used.

.. tip ::
    Data encoding is always LSB Byte first.

Static & dynamic feature
************************

LwPKT supports multiple instance in the same build, but there might be cases where each instance needs different protocol configuration,
such as enabled/disabled **from/to** fields or enabled/disabled **command** feature.

Some configuration features (See configuration chapter for full list of options) support static or dynamic configuration:

- **static** configuration is one configuration for all instances. Globally enabled or disabled feature
- **dynamic** configuration allows that each instance keeps its own protocol configuration.

In-place write (optional)
*************************

:c:func:`lwpkt_write` copies header, data and footer into the TX ringbuffer, and is all most applications need.
In-place write is an optional alternative, not required to use the library.

When the payload is already in a memory buffer, for example a DMA buffer, :c:func:`lwpkt_write_inplace`
builds the packet around it instead, without copying the data:

* Header is written directly in front of the data, into the *headroom*
* Footer (CRC and STOP byte) is written directly after the data, into the *tailroom*
* Function returns pointer to the first packet byte and the packet length

Use :c:func:`lwpkt_get_max_header_size` and :c:func:`lwpkt_get_max_footer_size` to size the headroom and tailroom.
Both are computed from the features currently enabled for the instance, so a dynamically disabled feature takes no room.

.. code-block:: c

    uint8_t buff[HEADROOM + PAYLOAD_LEN + TAILROOM];    /* HEADROOM >= lwpkt_get_max_header_size(&pkt),
                                                           TAILROOM >= lwpkt_get_max_footer_size(&pkt) */
    uint8_t* data = &buff[HEADROOM];
    uint8_t* packet;
    size_t packet_len;

    /* ... fill data[0 .. PAYLOAD_LEN - 1] ... */
    if (lwpkt_write_inplace(&pkt, to_addr, flags, cmd, data, PAYLOAD_LEN, HEADROOM, TAILROOM,
                            &packet, &packet_len) == lwpktOK) {
        /* Send packet[0 .. packet_len - 1], e.g. with DMA */
    }

.. note::
    In-place write does not use the TX ringbuffer and does not send any events.
    Sending the packet, and any locking around it, is up to the application.

.. tip::
    If the application only uses in-place write, the TX ringbuffer is not needed:
    pass ``NULL`` as ``tx_rb`` to :c:func:`lwpkt_init`. :c:func:`lwpkt_write` then returns :c:enumerator:`lwpktERR`.
    Likewise, ``rx_rb`` can be ``NULL`` for a transmit-only instance, and :c:func:`lwpkt_read` returns :c:enumerator:`lwpktERR`.

Event management
****************

LwPKT may operate in event mode, meaning that application receives notifications on different events:

* New packet has been received
* Timeout during packet receive

Timeout function is used when network doesn't transmit all bytes or if data got lost in the middle of transmission.
This is to make sure that packet protocol library easily recovers to be able to receive more packets in the future

.. warning::
    To use this feature, application must provide accurate timing in units of milliseconds
    to be able to properly handle timeout function.

.. literalinclude:: ../../examples/example_lwpkt_evt.c
    :language: c
    :linenos:
    :caption: LwPKT example with events

.. toctree::
    :maxdepth: 2
