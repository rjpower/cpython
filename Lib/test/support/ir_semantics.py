"""Builders for deliberate serialized IR recovery/position test images."""

import struct


def homed_words(code):
    """Remove placement/EMPTY proofs before mutating a synthetic test image."""
    import _opcode
    import dis

    contracts = _opcode.get_ir_contract()
    general_return = {
        dis._all_opmap['RETURN_VALUE_EMPTY']: dis.opmap['RETURN_VALUE'],
        dis._all_opmap['INSTRUMENTED_RETURN_VALUE_EMPTY']:
            dis.opmap['INSTRUMENTED_RETURN_VALUE'],
    }
    words = list(struct.unpack(f'<{len(code.co_code) // 8}Q', code.co_code))
    for i, word in enumerate(words):
        placed = contracts[word & 0xffff]
        ordinary = placed.ordinary_handler
        if _opcode.IR_ROLE_CARRY_HOME in placed.roles:
            assert placed.roles[1] == _opcode.IR_ROLE_CARRY_HOME
            assert contracts[ordinary].roles[1] == _opcode.IR_ROLE_NONE
            word &= ~(4095 << 28)
        words[i] = (word & ~0xffff) | general_return.get(ordinary, ordinary)
    return words


def semantic_table(exceptions=b"", records=()):
    records = tuple(records)
    if not exceptions and not records:
        return b""
    return (b"IRSC" + struct.pack("<III", 1, len(exceptions), len(records)) +
            exceptions + b"".join(struct.pack("<6i", *row) for row in records))


def semantic_parts(data):
    if not data:
        return b"", []
    magic, version, size, count = struct.unpack_from("<4sIII", data)
    assert (magic, version) == (b"IRSC", 1)
    assert len(data) == 16 + size + 24 * count
    return data[16:16 + size], list(struct.iter_unpack("<6i", data[16 + size:]))


def position_table(locations=b"", records=()):
    records = tuple(records)
    return (b"IRSM" + struct.pack("<III", 2, len(locations), len(records)) +
            locations + b"".join(struct.pack("<4i", *row) for row in records))


def position_parts(data):
    magic, version, size, count = struct.unpack_from("<4sIII", data)
    assert (magic, version) == (b"IRSM", 2)
    assert len(data) == 16 + size + 16 * count
    return data[16:16 + size], list(struct.iter_unpack("<4i", data[16 + size:]))


def observation_records(code):
    import _opcode
    _, positions = position_parts(code.co_linetable)
    recovery = _opcode.get_recovery_entries(code)
    assert not positions or len(positions) == len(recovery)
    return [(*row[:3], *(positions[i] if positions else (-1,) * 4), *row[3:])
            for i, row in enumerate(recovery)]


def observation_tables(locations, records, exceptions=b""):
    """Split deliberate ten-field observer fixtures into the two containers."""
    records = tuple(records)
    return {
        "co_exceptiontable": semantic_table(
            exceptions, [(*row[:3], *row[7:]) for row in records]),
        "co_linetable": position_table(locations, [row[3:7] for row in records]),
    }
