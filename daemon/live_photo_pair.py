"""Pair a completed JPEG and a seekable QuickTime recording without re-encoding."""

import os
from pathlib import Path
import stat
import struct
import sys
import uuid


_JPEG_LIMIT = 64 * 1024 * 1024
_MOV_LIMIT = 128 * 1024 * 1024
_MOV_HEADER_LIMIT = 256 * 1024
_JPEG_HEADER_LIMIT = 1024 * 1024
_COPY_BLOCK = 128 * 1024
_IDENTIFIER_KEY = b"com.apple.quicktime.content.identifier"
_STILL_KEY = b"com.apple.quicktime.still-image-time"
_STILL_SAMPLE = struct.pack(">IIB", 9, 1, 0xff)
_MATRIX = struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000)


def _read(source, count):
    data = source.read(count)
    if len(data) != count:
        raise ValueError("truncated media file")
    return data


def _open_input(path):
    # Open nonblocking so a wrong path cannot stall the post-capture worker.
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError("media input must be a regular file")
        return os.fdopen(fd, "rb")
    except BaseException:
        os.close(fd)
        raise


def _source_state(stream, limit):
    st = os.fstat(stream.fileno())
    if not 0 < st.st_size <= limit:
        raise ValueError("media input exceeds the size limit or is empty")
    return st.st_size, st.st_mtime_ns, st.st_ctime_ns


def _ifd(tiff, endian, offset):
    if offset < 8 or offset + 2 > len(tiff):
        raise ValueError("invalid Exif directory offset")
    count, = struct.unpack_from(endian + "H", tiff, offset)
    end = offset + 2 + count * 12
    if end + 4 > len(tiff):
        raise ValueError("truncated Exif directory")
    entries = [bytes(tiff[i:i+12]) for i in range(offset+2, end, 12)]
    return entries, struct.unpack_from(endian + "I", tiff, end)[0]


def _tag(endian, entry):
    return struct.unpack_from(endian + "H", entry)[0]


def _append_exif(tiff, payload):
    if len(tiff) % 2:
        tiff.append(0)
    offset = len(tiff)
    tiff.extend(payload)
    return offset


def _append_ifd(tiff, endian, entries, next_offset):
    entries.sort(key=lambda entry: _tag(endian, entry))
    payload = struct.pack(endian + "H", len(entries))
    payload += b"".join(entries) + struct.pack(endian + "I", next_offset)
    return _append_exif(tiff, payload)


def live_photo_tiff(identifier, original=None):
    tiff = bytearray(original if original is not None else b"MM\x00*\x00\x00\x00\x08" + bytes(6))
    endian = {b"II": "<", b"MM": ">"}.get(bytes(tiff[:2]))
    if endian is None or len(tiff) < 8:
        raise ValueError("invalid Exif TIFF header")
    magic, ifd0_offset = struct.unpack_from(endian + "HI", tiff, 2)
    if magic != 42:
        raise ValueError("unsupported Exif TIFF format")
    ifd0, next_ifd0 = _ifd(tiff, endian, ifd0_offset)
    pointers = [entry for entry in ifd0 if _tag(endian, entry) == 0x8769]
    if pointers:
        kind, count, offset = struct.unpack_from(endian + "HII", pointers[0], 2)
        if len(pointers) != 1 or kind != 4 or count != 1:
            raise ValueError("invalid Exif IFD pointer")
        exif, next_exif = _ifd(tiff, endian, offset)
    else:
        exif, next_exif = [], 0

    # Apple MakerNote is an independent big-endian IFD. Tag 17 is the pairing UUID.
    value = identifier.encode("ascii") + b"\0"
    maker = b"Apple iOS\0\x00\x01MM" + struct.pack(">HHHIII", 1, 17, 2, len(value), 32, 0)
    maker += value
    exif = [entry for entry in exif if _tag(endian, entry) != 0x927c]
    exif.append(struct.pack(endian + "HHII", 0x927c, 7, len(maker), _append_exif(tiff, maker)))
    new_exif = _append_ifd(tiff, endian, exif, next_exif)
    if pointers:
        # Original offsets, other Exif fields, and thumbnail IFD remain usable.
        entry_offset = ifd0_offset + 2 + 12 * ifd0.index(pointers[0])
        struct.pack_into(endian + "I", tiff, entry_offset + 8, new_exif)
    else:
        ifd0.append(struct.pack(endian + "HHII", 0x8769, 4, 1, new_exif))
        new_ifd0 = _append_ifd(tiff, endian, ifd0, next_ifd0)
        struct.pack_into(endian + "I", tiff, 4, new_ifd0)
    return bytes(tiff)


def _exif(identifier, original=None):
    payload = b"Exif\0\0" + live_photo_tiff(identifier, original)
    if len(payload) > 65533:
        raise ValueError("Exif segment too large after adding Live Photo ID")
    return b"\xff\xe1" + struct.pack(">H", len(payload) + 2) + payload


def _write_jpeg(source, output, size, identifier):
    if _read(source, 2) != b"\xff\xd8":
        raise ValueError("Live Photo still input is not a JPEG")
    output.write(b"\xff\xd8")
    paired = False
    indexed_preview = False
    while source.tell() < _JPEG_HEADER_LIMIT:
        if _read(source, 1) != b"\xff":
            raise ValueError("invalid JPEG marker")
        marker, = _read(source, 1)
        while marker == 0xff and source.tell() < _JPEG_HEADER_LIMIT:
            marker, = _read(source, 1)
        if marker in (0x00, 0x01) or 0xd0 <= marker <= 0xd9 or marker == 0xff:
            raise ValueError("unexpected marker before the JPEG image scan")
        size_bytes = _read(source, 2)
        segment_size, = struct.unpack(">H", size_bytes)
        if segment_size < 2 or source.tell() + segment_size-2 > size:
            raise ValueError("invalid JPEG segment length")
        payload = _read(source, segment_size-2)
        if marker == 0xe1 and payload.startswith(b"Exif\0\0"):
            if paired:
                raise ValueError("multiple Exif segments in the still image")
            output.write(_exif(identifier, payload[6:]))
            paired = True
        elif marker == 0xe2 and payload.startswith(b"MPF\0"):
            indexed_preview = True
        else:
            if marker == 0xda and not paired:
                output.write(_exif(identifier))
            output.write(bytes((0xff, marker)) + size_bytes + payload)
        if marker == 0xda:
            prefix = _read(source, 2)
            if prefix == b"\xff\xd9":
                raise ValueError("Live Photo 静帧缺少完整 JPEG 主图")
            if indexed_preview:
                # The stock MPF index addresses a separate small preview. The
                # paired still is a standalone JPEG with the original main scan.
                _copy_primary_jpeg(source, output, size, prefix)
            else:
                output.write(prefix)
                _copy_count(source, output, size-source.tell())
            return
    raise ValueError("JPEG headers exceed the scan limit")


def _copy_primary_jpeg(source, output, size, pending):
    while source.tell() < size:
        block = pending + _read(source, min(size-source.tell(), _COPY_BLOCK))
        end = block.find(b"\xff\xd9")
        if end >= 0:
            output.write(block[:end+2])
            return
        output.write(block[:-1])
        pending = block[-1:]
    raise ValueError("Live Photo JPEG 主图未写完")


def _atom(kind, payload):
    return struct.pack(">I4s", 8 + len(payload), kind) + payload


def _u32(*values):
    return struct.pack(">" + "I" * len(values), *values)


def _children(data):
    offset = 0
    for _ in range(1024):
        if offset == len(data):
            return
        if len(data) - offset < 8:
            raise ValueError("truncated QuickTime atom")
        size, kind = struct.unpack_from(">I4s", data, offset)
        if size < 8 or offset + size > len(data):
            raise ValueError("invalid nested QuickTime atom size")
        yield kind, data[offset+8:offset+size]
        offset += size
    if offset != len(data):
        raise ValueError("too many QuickTime atoms in the movie header")


def _unique(atoms, kind):
    matches = [payload for key, payload in atoms if key == kind]
    if len(matches) != 1:
        raise ValueError(f"expected one {kind.decode('ascii')} atom")
    return matches[0]


def _movie_header(payload):
    if len(payload) == 100 and payload[0] == 0:
        return struct.unpack_from(">II", payload, 12)
    if len(payload) == 112 and payload[0] == 1:
        return struct.unpack_from(">IQ", payload, 20)
    raise ValueError("unsupported QuickTime movie header")


def _track_number(payload):
    if len(payload) == 84 and payload[0] == 0:
        return struct.unpack_from(">I", payload, 12)[0]
    if len(payload) == 96 and payload[0] == 1:
        return struct.unpack_from(">I", payload, 20)[0]
    raise ValueError("unsupported QuickTime track header")


def _ticks(nanoseconds, timescale):
    return (nanoseconds * timescale + 500_000_000) // 1_000_000_000


def _trim_track(payload, movie_timescale, start_ns, duration):
    children = list(_children(payload))
    mdia = list(_children(_unique(children, b"mdia")))
    mdhd = _unique(mdia, b"mdhd")
    if len(mdhd) == 24 and mdhd[0] == 0:
        rate, media_duration = struct.unpack_from(">II", mdhd, 12)
    elif len(mdhd) == 36 and mdhd[0] == 1:
        rate, media_duration = struct.unpack_from(">IQ", mdhd, 20)
    else:
        raise ValueError("unsupported QuickTime media header")
    if not rate:
        raise ValueError("invalid media time scale")

    base = 0
    edits = [data for kind, data in children if kind == b"edts"]
    if edits:
        if len(edits) != 1:
            raise ValueError("multiple QuickTime track edits")
        table = _unique(list(_children(edits[0])), b"elst")
        if len(table) == 20 and table[:8] == _u32(0, 1):
            _, base, speed = struct.unpack_from(">IiI", table, 8)
        elif len(table) == 28 and table[:8] == _u32(0x01000000, 1):
            _, base, speed = struct.unpack_from(">QqI", table, 8)
        else:
            raise ValueError("existing QuickTime track edit is not a single continuous interval")
        if base < 0 or speed != 0x10000:
            raise ValueError("existing QuickTime track edit does not play at normal speed")
    start = base + _ticks(start_ns, rate)
    required = start + (duration * rate + movie_timescale - 1) // movie_timescale
    if required > media_duration:
        mdia = _extend_terminal_video_sample(mdia, mdhd, media_duration, required)

    header = bytearray(_unique(children, b"tkhd"))
    if header[0] == 0:
        struct.pack_into(">I", header, 20, duration)
    else:
        struct.pack_into(">Q", header, 28, duration)
    track_edit = _atom(b"edts", _atom(b"elst", struct.pack(">IIQqI", 0x01000000, 1,
                                                          duration, start, 0x10000)))
    body = []
    for kind, data in children:
        if kind == b"tkhd":
            body.extend((_atom(kind, header), track_edit))
        elif kind == b"mdia":
            body.append(_atom(kind, b"".join(_atom(key, value) for key, value in mdia)))
        elif kind != b"edts":
            body.append(_atom(kind, data))
    return b"".join(body)


def _extend_terminal_video_sample(mdia, mdhd, current, required):
    """Restore the duration of an existing terminal AU emitted by stock qtmux."""
    handler = _unique(mdia, b"hdlr")
    minf = list(_children(_unique(mdia, b"minf")))
    stbl = list(_children(_unique(minf, b"stbl")))
    stts = _unique(stbl, b"stts")
    stsz = _unique(stbl, b"stsz")
    if handler[8:12] != b"vide" or len(stsz) < 12 or len(stts) < 24 or len(stts) % 8:
        raise ValueError("requested Live Photo window exceeds available media")
    entries = list(struct.iter_unpack(">II", stts[8:]))
    samples, = struct.unpack_from(">I", stsz, 8)
    delta = required-current
    if (stts[:4] != bytes(4) or struct.unpack_from(">I", stts, 4)[0] != len(entries) or
            entries[-1] != (1, 0) or delta > entries[-2][1]+1 or
            sum(count for count, _ in entries) != samples or
            sum(count * ticks for count, ticks in entries) != current):
        raise ValueError("requested Live Photo window exceeds available media")
    stts = stts[:-4] + _u32(delta)
    stbl_data = b"".join(_atom(kind, stts if kind == b"stts" else data) for kind, data in stbl)
    minf_data = b"".join(_atom(kind, stbl_data if kind == b"stbl" else data) for kind, data in minf)
    header = bytearray(mdhd)
    struct.pack_into(">I" if mdhd[0] == 0 else ">Q", header, 16 if mdhd[0] == 0 else 24, required)
    return [(kind, header if kind == b"mdhd" else minf_data if kind == b"minf" else data)
            for kind, data in mdia]


def _content_metadata(atoms, identifier):
    # AVFoundation writes QuickTime meta without a FullBox prefix. Preserve the
    # prefix and any other items when a muxer has already supplied mdta tags.
    updated = []
    handled = False
    for kind, payload in atoms:
        if kind != b"meta":
            updated.append((kind, payload))
            continue
        full_prefix = bytes(4) if payload.startswith(bytes(4)) else b""
        metadata = list(_children(payload[len(full_prefix):]))
        handler = _unique(metadata, b"hdlr")
        if handler[8:12] != b"mdta":
            updated.append((kind, payload))
            continue
        if handled:
            raise ValueError("multiple QuickTime metadata containers")
        handled = True
        keys = _unique(metadata, b"keys")
        if len(keys) < 8 or keys[:4] != bytes(4):
            raise ValueError("unsupported QuickTime metadata keys")
        names = list(_children(keys[8:]))
        if struct.unpack_from(">I", keys, 4)[0] != len(names) or (b"mdta", _IDENTIFIER_KEY) in names:
            raise ValueError("invalid metadata key count or movie is already paired")
        item = _atom(_u32(len(names)+1), _atom(b"data", _u32(1, 0) + identifier))
        fields = []
        found_items = False
        for field, content in metadata:
            if field == b"keys":
                content = _u32(0, len(names)+1) + keys[8:] + _atom(b"mdta", _IDENTIFIER_KEY)
            elif field == b"ilst":
                if found_items:
                    raise ValueError("multiple QuickTime metadata item lists")
                content += item
                found_items = True
            fields.append(_atom(field, content))
        if not found_items:
            fields.append(_atom(b"ilst", item))
        updated.append((kind, full_prefix + b"".join(fields)))
    if not handled:
        handler = _atom(b"hdlr", _u32(0, 0) + b"mdta" + bytes(14))
        keys = _atom(b"keys", _u32(0, 1) + _atom(b"mdta", _IDENTIFIER_KEY))
        item = _atom(_u32(1), _atom(b"data", _u32(1, 0) + identifier))
        updated.append((b"meta", handler + keys + _atom(b"ilst", item)))
    return updated


def _handler(kind, component, name):
    return _atom(b"hdlr", _u32(0) + component + kind + b"appl" + bytes(8)
                 + bytes([len(name)]) + name)


def _still_track(track_id, timescale, anchor, duration, sample_offset):
    header = _atom(b"tkhd", _u32(15, 0, 0, track_id, 0, anchor+duration)
                   + bytes(16) + _MATRIX + bytes(8))
    entries = (_u32(anchor, 0xffffffff, 0x10000) if anchor else b"") + _u32(duration, 0, 0x10000)
    edits = _atom(b"edts", _atom(b"elst", _u32(0, 2 if anchor else 1) + entries))
    media_header = _atom(b"mdhd", _u32(0, 0, 0, timescale, duration) + struct.pack(">HH", 0x55c4, 0))
    generic = _atom(b"gmhd", _atom(b"gmin", _u32(0, 0x00408000, 0x80008000, 0)))
    data_ref = _atom(b"dinf", _atom(b"dref", _u32(0, 1) + _atom(b"alis", _u32(1))))
    still_key = _atom(b"keyd", b"mdta" + _STILL_KEY)
    still_type = _atom(b"dtyp", _u32(0, 0x41))  # signed 8-bit
    keys = _atom(b"keys", _atom(_u32(1), still_key + still_type))
    description = _atom(b"mebx", bytes(6) + struct.pack(">H", 1) + keys)
    samples = (_atom(b"stsd", _u32(0, 1) + description)
               + _atom(b"stts", _u32(0, 1, 1, duration))
               + _atom(b"stsc", _u32(0, 1, 1, 1, 1))
               + _atom(b"stsz", _u32(0, len(_STILL_SAMPLE), 1))
               + _atom(b"stco", _u32(0, 1, sample_offset)))
    media = (media_header + _handler(b"meta", b"mhlr", b"Core Media Metadata")
             + _atom(b"minf", generic + _handler(b"alis", b"dhlr", b"Core Media Data Handler")
                     + data_ref + _atom(b"stbl", samples)))
    return _atom(b"trak", header + edits + _atom(b"mdia", media))


def _paired_moov(payload, identifier, still_ns, sample_offset, visible_start_ns, visible_duration_ns):
    atoms = list(_children(payload))
    movie_header = _unique(atoms, b"mvhd")
    timescale, movie_duration = _movie_header(movie_header)
    if visible_duration_ns is not None:
        visible_duration = _ticks(visible_duration_ns, timescale)
        if not 0 < visible_duration <= 0xffffffff or _ticks(visible_start_ns, timescale) >= movie_duration:
            raise ValueError("requested Live Photo window is outside the source movie")
        movie_duration = visible_duration
    anchor = _ticks(still_ns, timescale)
    if timescale == 0 or not 0 <= anchor < movie_duration <= 0xffffffff:
        raise ValueError("still timestamp outside the movie")
    duration = min(movie_duration-anchor, max(1, timescale//30))
    track_ids = set()
    video = False
    for index, (kind, data) in enumerate(atoms):
        if kind == b"mvex":
            raise ValueError("fragmented movies are unsupported")
        if kind == b"trak":
            children = list(_children(data))
            track_id = _track_number(_unique(children, b"tkhd"))
            handler = _unique(list(_children(_unique(children, b"mdia"))), b"hdlr")
            if track_id == 0 or track_id in track_ids or len(handler) < 12:
                raise ValueError("invalid QuickTime track")
            track_ids.add(track_id)
            video |= handler[8:12] == b"vide"
            if visible_duration_ns is not None:
                atoms[index] = kind, _trim_track(data, timescale, visible_start_ns, movie_duration)
    if not video or max(track_ids) >= 0xfffffffe:
        raise ValueError("movie needs a video track and an available metadata track ID")
    new_track = max(track_ids)+1
    new_header = bytearray(movie_header[:-4] + _u32(new_track+1))
    if visible_duration_ns is not None:
        struct.pack_into(">I" if new_header[0] == 0 else ">Q", new_header,
                         16 if new_header[0] == 0 else 24, movie_duration)
    children = _content_metadata(atoms, identifier.encode("ascii"))
    body = b"".join(_atom(kind, new_header if kind == b"mvhd" else content) for kind, content in children)
    return _atom(b"moov", body + _still_track(new_track, timescale, anchor, duration, sample_offset))


def _write_mov(source, output, size, identifier, still_ns, visible_start_ns, visible_duration_ns):
    position = 0
    moov = None
    have_mdat = False
    zero_size_tail = None
    for _ in range(256):
        if position == size:
            break
        source.seek(position)
        atom_size, kind = struct.unpack(">I4s", _read(source, 8))
        header_size = 8
        extends_to_end = atom_size == 0
        if atom_size == 1:
            atom_size, = struct.unpack(">Q", _read(source, 8))
            header_size = 16
        elif extends_to_end:
            atom_size = size-position
        if atom_size < header_size or position+atom_size > size:
            raise ValueError("invalid QuickTime top-level atom size")
        if kind == b"moof":
            raise ValueError("fragmented movies are unsupported")
        if kind == b"moov":
            if moov is not None or atom_size > _MOV_HEADER_LIMIT:
                raise ValueError("duplicate or oversized QuickTime movie header")
            moov = position, atom_size, header_size
        elif kind == b"mdat":
            have_mdat = True
        if extends_to_end and kind != b"moov":
            zero_size_tail = position, atom_size, header_size, kind
        position += atom_size
    if position != size:
        raise ValueError("too many QuickTime top-level atoms")
    if moov is None or not have_mdat:
        raise ValueError("expected a seekable QuickTime movie with media data")
    position, atom_size, header_size = moov
    source.seek(position + header_size)
    new_header = _paired_moov(_read(source, atom_size-header_size), identifier, still_ns, size+8,
                              visible_start_ns, visible_duration_ns)

    # Original media stays at exactly the same offsets. The old moov is sized
    # explicitly and becomes free space, including when it was a terminal zero-size atom.
    # A terminal non-moov zero-size atom is also closed before appending anything.
    replacements = [(position, atom_size, header_size, b"free")]
    if zero_size_tail is not None:
        replacements.append(zero_size_tail)
    source.seek(0)
    for offset, length, header, atom_kind in replacements:
        _copy_count(source, output, offset-source.tell())
        if header == 16:
            output.write(struct.pack(">I4sQ", 1, atom_kind, length))
        else:
            output.write(struct.pack(">I4s", length, atom_kind))
        source.seek(header, os.SEEK_CUR)
    _copy_count(source, output, size-source.tell())
    if output.tell() != size:
        raise ValueError("source movie changed while copying")
    output.write(_atom(b"mdat", _STILL_SAMPLE))
    output.write(new_header)


def _copy_count(source, output, count):
    while count > 0:
        block = _read(source, min(count, _COPY_BLOCK))
        output.write(block)
        count -= len(block)


def write_paired_movie(source, destination, identifier, still_ns, visible_start_ns, visible_duration_ns):
    # The caller publishes its private staging directory only on success.
    with _open_input(source) as movie, open(destination, "xb") as output:
        state = _source_state(movie, _MOV_LIMIT)
        _write_mov(movie, output, state[0], identifier, still_ns, visible_start_ns, visible_duration_ns)
        if _source_state(movie, _MOV_LIMIT) != state:
            raise ValueError("movie source changed while pairing")
        output.flush()
        os.fsync(output.fileno())


def pair_live_photo(jpeg_source, movie_source, still_ns, jpeg_output, movie_output, *,
                    visible_start_ns=0, visible_duration_ns=None):
    """Write fresh JPEG/MOV outputs and return their common asset identifier.

    The anchor is an integer number of nanoseconds from the movie's displayed start.
    An optional visible window hides earlier decode samples using QuickTime edits.
    Pass staging paths if a caller needs to decide when to publish the completed files.
    """
    if type(still_ns) is not int or not 0 <= still_ns < 2**63:
        raise ValueError("expected a nonnegative still timestamp in nanoseconds")
    if type(visible_start_ns) is not int or not 0 <= visible_start_ns < 2**63:
        raise ValueError("expected a nonnegative visible start in nanoseconds")
    if visible_duration_ns is None:
        if visible_start_ns:
            raise ValueError("a visible start requires a duration")
    elif type(visible_duration_ns) is not int or not 0 < visible_duration_ns < 2**63:
        raise ValueError("expected a positive visible duration in nanoseconds")
    identifier = str(uuid.uuid4()).upper()
    created = []
    try:
        with _open_input(jpeg_source) as jpeg, _open_input(movie_source) as movie:
            jpeg_state = _source_state(jpeg, _JPEG_LIMIT)
            movie_state = _source_state(movie, _MOV_LIMIT)
            for path, source, writer, args in (
                (jpeg_output, jpeg, _write_jpeg, (jpeg_state[0], identifier)),
                (movie_output, movie, _write_mov, (movie_state[0], identifier, still_ns,
                                                  visible_start_ns, visible_duration_ns)),
            ):
                with open(path, "xb") as output:
                    info = os.fstat(output.fileno())
                    created.append((Path(path), info))
                    writer(source, output, *args)
                    output.flush()
                    os.fsync(output.fileno())
            if jpeg_state != _source_state(jpeg, _JPEG_LIMIT) or movie_state != _source_state(movie, _MOV_LIMIT):
                raise ValueError("media source changed while pairing")
    except BaseException:
        for path, info in created:
            try:
                if os.path.samestat(info, path.lstat()):
                    path.unlink()
            except FileNotFoundError:
                pass
        raise
    return identifier


if __name__ == "__main__":
    try:
        _, jpeg, movie, timestamp, out_jpeg, out_movie, *trim = sys.argv
        if len(trim) not in (0, 2):
            raise ValueError("expected visible start and duration in nanoseconds")
        options = dict(visible_start_ns=int(trim[0]), visible_duration_ns=int(trim[1])) if trim else {}
        print(pair_live_photo(jpeg, movie, int(timestamp), out_jpeg, out_movie, **options))
    except (OSError, ValueError) as error:
        sys.exit(str(error))
