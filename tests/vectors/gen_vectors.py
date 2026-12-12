#!/usr/bin/env python3
"""Generate golden LwPKT test vectors for the regression tests.

Each vector is a raw byte stream plus what a receiver must make of it: either a valid
packet with its decoded fields, or the error the parser must report.

The packets are encoded by the small reference encoder in this file. It is written
straight from the wire format, independently of the C library and of the Python port,
so the vectors check both of them instead of freezing whatever they currently do.

Wire format (every field between START and STOP is optional, except LEN):

    START | FROM TO | FLAGS | CMD | LEN | DATA | CRC | STOP
    0xAA                                              0x55

    - FROM/TO and CMD are a single byte, or a 7-bit varint when "extended".
    - FLAGS and LEN are always varints.
    - CRC covers everything between START and CRC. It is CRC-8 (reflected poly 0x8C,
      init 0) or CRC-32 (same as zlib), sent LSB first.

Run from anywhere:

    python3 tests/vectors/gen_vectors.py

Writes, next to this script:

    test_vectors.c  - C table consumed by tests/test_main.c
    vectors.json    - the same vectors for the Python tests
"""
import dataclasses
import enum
import json
import pathlib
import zlib
from typing import Final, Iterator

START_BYTE: Final[int] = 0xAA
STOP_BYTE: Final[int] = 0x55

# Vectors assume the C library default LWPKT_CFG_MAX_DATA_LEN. The C test refuses to
# build if the configuration uses a different value.
MAX_DATA_LEN: Final[int] = 256

# Payload lengths of valid packets: empty, 1 byte, one where LEN becomes a 2-byte varint
# (127 -> 128), and the largest one the receiver accepts.
PAYLOAD_LENGTHS: Final[tuple[int, ...]] = (0, 1, 13, 127, 128, MAX_DATA_LEN)

# Values for varint fields, chosen at every point where the encoding grows by one byte
VARINT_VALUES: Final[tuple[int, ...]] = (
    0x00000000, 0x00000001, 0x0000007F, 0x00000080, 0x00003FFF, 0x00004000,
    0x001FFFFF, 0x00200000, 0x0FFFFFFF, 0x10000000, 0xFFFFFFFF,
)

# Values for single-byte fields (non-extended address and command)
BYTE_VALUES: Final[tuple[int, ...]] = (0x00, 0x01, 0x7F, 0x80, 0xAA, 0x55, 0xFE, 0xFF)

# Largest number of bytes a 32-bit varint may use, more is a parser error
FIELD_MAX_ENC_BYTES: Final[int] = 5

SCRIPT_DIR: Final[pathlib.Path] = pathlib.Path(__file__).resolve().parent


class Wire(enum.IntFlag):
    """Optional packet fields present on the wire.

    Bit values must match the TV_* defines in test_vectors.h (the generated C file
    checks this at compile time).
    """
    ADDR = 0x01
    ADDR_EXT = 0x02
    FLAGS = 0x04
    CMD = 0x08
    CMD_EXT = 0x10
    CRC = 0x20
    CRC32 = 0x40

    def describe(self) -> str:
        """Human readable name, e.g. 'addr+cmd_ext+crc32', used in vector names."""
        names = [flag.name.lower() for flag in Wire if flag in self]
        return '+'.join(names) if names else 'none'


class Result(enum.Enum):
    """What the parser must report for a stream. Values are the C lwpktr_t names."""
    VALID = 'lwpktVALID'      # Complete, valid packet
    INPROG = 'lwpktINPROG'    # Stream ends in the middle of a packet
    ERR = 'lwpktERR'          # A from/to/flags/cmd varint uses too many bytes
    ERRMEM = 'lwpktERRMEM'    # LEN is too large, or its varint uses too many bytes
    ERRCRC = 'lwpktERRCRC'    # CRC does not match
    ERRSTOP = 'lwpktERRSTOP'  # Wrong byte where STOP is expected


@dataclasses.dataclass(frozen=True)
class Fields:
    """Values of the packet header fields."""
    addr_from: int = 0
    addr_to: int = 0
    flags: int = 0
    cmd: int = 0


@dataclasses.dataclass(frozen=True)
class Packet:
    """An encoded packet, kept in parts so that error vectors can damage one part."""
    header: bytes  # FROM, TO, FLAGS and CMD, whichever are present
    length: bytes  # LEN varint
    data: bytes
    crc: bytes     # Empty when CRC is not used

    @property
    def stream(self) -> bytes:
        """The complete packet as sent on the wire."""
        return bytes((START_BYTE,)) + self.header + self.length + self.data + self.crc + bytes((STOP_BYTE,))

    @property
    def data_offset(self) -> int:
        """Position of the first payload byte in the stream."""
        return 1 + len(self.header) + len(self.length)


@dataclasses.dataclass(frozen=True)
class Vector:
    """One test vector: a byte stream and what the receiver must make of it."""
    name: str
    wire: Wire
    stream: bytes
    result: Result
    fields: Fields = Fields()
    data_offset: int = 0
    data_len: int = 0


# ---------------------------------------------------------------------------
# Reference encoder
# ---------------------------------------------------------------------------

def varint_encode(value: int) -> bytes:
    """Encode a value as 7-bit groups, least significant group first, MSB set on all but the last byte."""
    out = bytearray()
    while True:
        group = value & 0x7F
        value >>= 7
        if value:
            out.append(group | 0x80)
        else:
            out.append(group)
            return bytes(out)


def crc8(data: bytes) -> int:
    """CRC-8, reflected polynomial 0x8C, init 0, no final XOR."""
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8C if crc & 0x01 else crc >> 1
    return crc


def encode_header(wire: Wire, fields: Fields) -> bytes:
    """Encode the optional header fields in wire order: FROM, TO, FLAGS, CMD."""
    out = bytearray()
    if Wire.ADDR in wire:
        if Wire.ADDR_EXT in wire:
            out += varint_encode(fields.addr_from) + varint_encode(fields.addr_to)
        else:
            out += bytes((fields.addr_from, fields.addr_to))
    if Wire.FLAGS in wire:
        out += varint_encode(fields.flags)
    if Wire.CMD in wire:
        if Wire.CMD_EXT in wire:
            out += varint_encode(fields.cmd)
        else:
            out.append(fields.cmd)
    return bytes(out)


def encode_crc(wire: Wire, covered: bytes) -> bytes:
    """CRC bytes for everything between START and CRC, or nothing when CRC is off."""
    if Wire.CRC not in wire:
        return b''
    if Wire.CRC32 in wire:
        return zlib.crc32(covered).to_bytes(4, 'little')
    return crc8(covered).to_bytes(1, 'little')


def encode_packet(wire: Wire, fields: Fields, data: bytes) -> Packet:
    """Encode one packet."""
    header = encode_header(wire, fields)
    length = varint_encode(len(data))
    return Packet(header=header, length=length, data=data, crc=encode_crc(wire, header + length + data))


# ---------------------------------------------------------------------------
# Vector inputs
# ---------------------------------------------------------------------------

def all_wire_formats() -> Iterator[Wire]:
    """Every distinct wire format.

    An "extended" or "CRC-32" option only changes the stream when its parent field is
    present, so it is never set without the parent. That leaves 3 * 2 * 3 * 3 = 54 formats.
    """
    addr_options = (Wire(0), Wire.ADDR, Wire.ADDR | Wire.ADDR_EXT)
    flags_options = (Wire(0), Wire.FLAGS)
    cmd_options = (Wire(0), Wire.CMD, Wire.CMD | Wire.CMD_EXT)
    crc_options = (Wire(0), Wire.CRC, Wire.CRC | Wire.CRC32)
    for addr in addr_options:
        for flags in flags_options:
            for cmd in cmd_options:
                for crc in crc_options:
                    yield addr | flags | cmd | crc


def pick(values: tuple[int, ...], index: int, field_no: int) -> int:
    """Pick a value for one field of vector number `index`.

    Every field walks through its list with a different step, so the vectors cover many
    combinations of short and long encodings instead of always pairing the same values.
    """
    step = (1, 3, 5, 7)[field_no]
    return values[(index * step + field_no) % len(values)]


def pick_fields(wire: Wire, index: int) -> Fields:
    """Field values for vector number `index`, in range for the given wire format."""
    addr_values = VARINT_VALUES if Wire.ADDR_EXT in wire else BYTE_VALUES
    cmd_values = VARINT_VALUES if Wire.CMD_EXT in wire else BYTE_VALUES
    return Fields(
        addr_from=pick(addr_values, index, 0),
        addr_to=pick(addr_values, index, 1),
        flags=pick(VARINT_VALUES, index, 2),
        cmd=pick(cmd_values, index, 3),
    )


def max_fields(wire: Wire) -> Fields:
    """Largest value every field can carry, to cover the longest varints."""
    addr_max = 0xFFFFFFFF if Wire.ADDR_EXT in wire else 0xFF
    cmd_max = 0xFFFFFFFF if Wire.CMD_EXT in wire else 0xFF
    return Fields(addr_from=addr_max, addr_to=addr_max, flags=0xFFFFFFFF, cmd=cmd_max)


def make_payload(length: int, seed: int) -> bytes:
    """Deterministic payload. It contains START and STOP byte values on purpose:
    the receiver must not treat them specially inside DATA."""
    return bytes((seed + i * 7) & 0xFF for i in range(length))


def present_fields(wire: Wire, fields: Fields) -> Fields:
    """Zero the fields that are not on the wire, so the vector only states what it carries."""
    return Fields(
        addr_from=fields.addr_from if Wire.ADDR in wire else 0,
        addr_to=fields.addr_to if Wire.ADDR in wire else 0,
        flags=fields.flags if Wire.FLAGS in wire else 0,
        cmd=fields.cmd if Wire.CMD in wire else 0,
    )


def valid_vector(name: str, wire: Wire, fields: Fields, data: bytes) -> Vector:
    """Vector holding one complete, valid packet."""
    packet = encode_packet(wire, fields, data)
    return Vector(name=name, wire=wire, stream=packet.stream, result=Result.VALID,
                  fields=present_fields(wire, fields), data_offset=packet.data_offset, data_len=len(data))


# ---------------------------------------------------------------------------
# Vector sets
# ---------------------------------------------------------------------------

def valid_vectors() -> list[Vector]:
    """Valid packets for every wire format and payload length."""
    vectors = []
    index = 0
    for wire in all_wire_formats():
        prefix = f'valid/{wire.describe()}'
        for length in PAYLOAD_LENGTHS:
            fields = pick_fields(wire, index)
            vectors.append(valid_vector(f'{prefix}/len{length}', wire, fields, make_payload(length, index)))
            index += 1
        # Every field at its largest and the longest payload: the longest header the format can have
        vectors.append(valid_vector(f'{prefix}/max_fields', wire, max_fields(wire), make_payload(MAX_DATA_LEN, index)))
        index += 1
    return vectors


def error_vectors() -> list[Vector]:
    """Damaged packets for every wire format, each one breaking a single rule."""
    vectors = []
    for index, wire in enumerate(all_wire_formats()):
        prefix = f'error/{wire.describe()}'
        good = encode_packet(wire, pick_fields(wire, index), make_payload(4, index))

        def add(case: str, stream: bytes, result: Result) -> None:
            vectors.append(Vector(name=f'{prefix}/{case}', wire=wire, stream=stream, result=result))

        # Everything up to (not including) LEN, to build streams that break LEN or a header field
        start_and_header = bytes((START_BYTE,)) + good.header

        if Wire.CRC in wire:
            add('crc_byte_flipped',
                dataclasses.replace(good, crc=flip_first_byte(good.crc)).stream, Result.ERRCRC)
            add('data_byte_flipped',
                dataclasses.replace(good, data=flip_first_byte(good.data)).stream, Result.ERRCRC)

        add('stop_byte_wrong', good.stream[:-1] + b'\x00', Result.ERRSTOP)

        # Streams that end early: the receiver keeps waiting for the rest
        add('truncated_before_stop', good.stream[:-1], Result.INPROG)
        add('truncated_after_start', bytes((START_BYTE,)), Result.INPROG)

        # LEN one above the limit, and a LEN varint longer than the limit can ever need.
        # The parser stops at LEN, so nothing after it is needed.
        add('len_above_max', start_and_header + varint_encode(MAX_DATA_LEN + 1), Result.ERRMEM)
        add('len_too_many_bytes', start_and_header + b'\x80\x80\x01', Result.ERRMEM)

        # A header varint that never ends within FIELD_MAX_ENC_BYTES bytes
        endless_varint = b'\x80' * FIELD_MAX_ENC_BYTES
        for field, bad_header in endless_header_fields(wire, endless_varint):
            add(f'{field}_too_many_bytes', bytes((START_BYTE,)) + bad_header, Result.ERR)
    return vectors


def flip_first_byte(data: bytes) -> bytes:
    """Return data with all bits of its first byte inverted."""
    return bytes((data[0] ^ 0xFF,)) + data[1:]


def endless_header_fields(wire: Wire, endless_varint: bytes) -> Iterator[tuple[str, bytes]]:
    """For every varint header field, yield (field name, header bytes up to and including
    that field), with the field replaced by a varint that never terminates.

    Fields in front of the damaged one are encoded with value 0: their value does not matter.
    """
    zero = Fields()
    if Wire.ADDR_EXT in wire:
        yield 'from', endless_varint
        yield 'to', varint_encode(zero.addr_from) + endless_varint
    if Wire.FLAGS in wire:
        yield 'flags', encode_header(wire & (Wire.ADDR | Wire.ADDR_EXT), zero) + endless_varint
    if Wire.CMD_EXT in wire:
        yield 'cmd', encode_header(wire & (Wire.ADDR | Wire.ADDR_EXT | Wire.FLAGS), zero) + endless_varint


# ---------------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------------

def c_wire_expr(wire: Wire) -> str:
    """C expression for a wire format, e.g. 'TV_ADDR | TV_CRC'."""
    names = [f'TV_{flag.name}' for flag in Wire if flag in wire]
    return ' | '.join(names) if names else '0'


def c_byte_array(name: str, data: bytes) -> str:
    """C definition of a static byte array, 16 bytes per line."""
    lines = []
    for pos in range(0, len(data), 16):
        lines.append('    ' + ', '.join(f'0x{b:02X}' for b in data[pos:pos + 16]) + ',')
    return f'static const uint8_t {name}[] = {{\n' + '\n'.join(lines) + '\n};\n'


def c_vector_entry(vector: Vector, array_name: str) -> str:
    """C initializer of one tv_t entry, on a single line."""
    entry = f'.name = "{vector.name}", .stream = {array_name}, .stream_len = sizeof({array_name}), ' \
            f'.wire = {c_wire_expr(vector.wire)}, .exp_res = {vector.result.value}'
    if vector.result is Result.VALID:
        f = vector.fields
        entry += f', .from = 0x{f.addr_from:X}, .to = 0x{f.addr_to:X}, .flags = 0x{f.flags:X}, ' \
                 f'.cmd = 0x{f.cmd:X}, .data_offset = {vector.data_offset}, .data_len = {vector.data_len}'
    return f'    {{{entry}}},\n'


def write_c(vectors: list[Vector], path: pathlib.Path) -> None:
    """Write the C vector table."""
    out = [
        '/*\n'
        ' * AUTO-GENERATED by tests/vectors/gen_vectors.py - DO NOT EDIT.\n'
        ' * Change the generator and run it again instead.\n'
        ' */\n'
        '#include "test_vectors.h"\n'
        '\n'
        '/* Generator and C test must agree on the feature bits and the data length limit */\n',
    ]
    for flag in Wire:
        out.append(f'_Static_assert(TV_{flag.name} == 0x{flag.value:02X}, "TV_{flag.name} differs from generator");\n')
    out.append(f'_Static_assert(TV_GEN_MAX_DATA_LEN == {MAX_DATA_LEN}, "TV_GEN_MAX_DATA_LEN differs from generator");\n\n')

    for number, vector in enumerate(vectors):
        out.append(f'/* {vector.name} */\n')
        out.append(c_byte_array(f'stream_{number}', vector.stream))
        out.append('\n')

    out.append('const tv_t test_vectors[] = {\n')
    for number, vector in enumerate(vectors):
        out.append(c_vector_entry(vector, f'stream_{number}'))
    out.append('};\n\n')
    out.append('const size_t test_vectors_count = sizeof(test_vectors) / sizeof(test_vectors[0]);\n')
    path.write_text(''.join(out))


def write_json(vectors: list[Vector], path: pathlib.Path) -> None:
    """Write the vectors as JSON for the Python tests."""
    entries = []
    for vector in vectors:
        entries.append({
            'name': vector.name,
            'wire': {flag.name.lower(): flag in vector.wire for flag in Wire},
            'result': vector.result.name,
            'from': vector.fields.addr_from,
            'to': vector.fields.addr_to,
            'flags': vector.fields.flags,
            'cmd': vector.fields.cmd,
            'data_offset': vector.data_offset,
            'data_len': vector.data_len,
            'stream': vector.stream.hex(),
        })
    # One vector per line keeps diffs readable when vectors change
    lines = ',\n'.join('  ' + json.dumps(entry) for entry in entries)
    path.write_text('[\n' + lines + '\n]\n')


def main() -> None:
    vectors = valid_vectors() + error_vectors()
    write_c(vectors, SCRIPT_DIR / 'test_vectors.c')
    write_json(vectors, SCRIPT_DIR / 'vectors.json')
    print(f'Generated {len(vectors)} vectors into {SCRIPT_DIR}')


if __name__ == '__main__':
    main()
