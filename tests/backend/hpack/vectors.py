#!/usr/bin/env python3
"""Vectors for Std.Net.Http.Internal.Huffman and Std.Net.Http.Internal.Hpack (tests/backend/hpack.cmake).

Checks the module's Huffman tables against a copy of RFC 7541 Appendix B kept here, then runs one manifest through
the harness (tests/backend/hpack/harness.nra) and checks every output:

- the RFC 7541 Appendix C examples (C.2 to C.6), with the dynamic table after each block;
- Huffman coding of every octet and of random strings against a reference coder written here;
- the decoding errors of RFC 7541: padding over 7 bits, padding that is not all ones, EOS in a string, size
  updates above the advertised size or after the first field, index 0, indices past the tables, truncated and
  oversized integers and strings;
- the header list limit and non-UTF-8 fields, which leave the table in step;
- the encoder's output, decoded by the reference decoder here, by the module's decoder and, when the runtime has
  HTTP/2, by the host's nghttp2; and nghttp2's output decoded by the module.
"""

import argparse
import pathlib
import random
import re
import subprocess
import sys

MaxSteps = 4_000_000_000

# RFC 7541 Appendix B: the code of each symbol 0 to 256, as (code, length in bits).
ReferenceCodes = [
    (8184, 13), (8388568, 23), (268435426, 28), (268435427, 28), (268435428, 28), (268435429, 28), (268435430, 28),
    (268435431, 28), (268435432, 28), (16777194, 24), (1073741820, 30), (268435433, 28), (268435434, 28),
    (1073741821, 30), (268435435, 28), (268435436, 28), (268435437, 28), (268435438, 28), (268435439, 28),
    (268435440, 28), (268435441, 28), (268435442, 28), (1073741822, 30), (268435443, 28), (268435444, 28),
    (268435445, 28), (268435446, 28), (268435447, 28), (268435448, 28), (268435449, 28), (268435450, 28),
    (268435451, 28), (20, 6), (1016, 10), (1017, 10), (4090, 12), (8185, 13), (21, 6), (248, 8), (2042, 11),
    (1018, 10), (1019, 10), (249, 8), (2043, 11), (250, 8), (22, 6), (23, 6), (24, 6), (0, 5), (1, 5), (2, 5),
    (25, 6), (26, 6), (27, 6), (28, 6), (29, 6), (30, 6), (31, 6), (92, 7), (251, 8), (32764, 15), (32, 6),
    (4091, 12), (1020, 10), (8186, 13), (33, 6), (93, 7), (94, 7), (95, 7), (96, 7), (97, 7), (98, 7), (99, 7),
    (100, 7), (101, 7), (102, 7), (103, 7), (104, 7), (105, 7), (106, 7), (107, 7), (108, 7), (109, 7), (110, 7),
    (111, 7), (112, 7), (113, 7), (114, 7), (252, 8), (115, 7), (253, 8), (8187, 13), (524272, 19), (8188, 13),
    (16380, 14), (34, 6), (32765, 15), (3, 5), (35, 6), (4, 5), (36, 6), (5, 5), (37, 6), (38, 6), (39, 6), (6, 5),
    (116, 7), (117, 7), (40, 6), (41, 6), (42, 6), (7, 5), (43, 6), (118, 7), (44, 6), (8, 5), (9, 5), (45, 6),
    (119, 7), (120, 7), (121, 7), (122, 7), (123, 7), (32766, 15), (2044, 11), (16381, 14), (8189, 13),
    (268435452, 28), (1048550, 20), (4194258, 22), (1048551, 20), (1048552, 20), (4194259, 22), (4194260, 22),
    (4194261, 22), (8388569, 23), (4194262, 22), (8388570, 23), (8388571, 23), (8388572, 23), (8388573, 23),
    (8388574, 23), (16777195, 24), (8388575, 23), (16777196, 24), (16777197, 24), (4194263, 22), (8388576, 23),
    (16777198, 24), (8388577, 23), (8388578, 23), (8388579, 23), (8388580, 23), (2097116, 21), (4194264, 22),
    (8388581, 23), (4194265, 22), (8388582, 23), (8388583, 23), (16777199, 24), (4194266, 22), (2097117, 21),
    (1048553, 20), (4194267, 22), (4194268, 22), (8388584, 23), (8388585, 23), (2097118, 21), (8388586, 23),
    (4194269, 22), (4194270, 22), (16777200, 24), (2097119, 21), (4194271, 22), (8388587, 23), (8388588, 23),
    (2097120, 21), (2097121, 21), (4194272, 22), (2097122, 21), (8388589, 23), (4194273, 22), (8388590, 23),
    (8388591, 23), (1048554, 20), (4194274, 22), (4194275, 22), (4194276, 22), (8388592, 23), (4194277, 22),
    (4194278, 22), (8388593, 23), (67108832, 26), (67108833, 26), (1048555, 20), (524273, 19), (4194279, 22),
    (8388594, 23), (4194280, 22), (33554412, 25), (67108834, 26), (67108835, 26), (67108836, 26), (134217694, 27),
    (134217695, 27), (67108837, 26), (16777201, 24), (33554413, 25), (524274, 19), (2097123, 21), (67108838, 26),
    (134217696, 27), (134217697, 27), (67108839, 26), (134217698, 27), (16777202, 24), (2097124, 21), (2097125, 21),
    (67108840, 26), (67108841, 26), (268435453, 28), (134217699, 27), (134217700, 27), (134217701, 27),
    (1048556, 20), (16777203, 24), (1048557, 20), (2097126, 21), (4194281, 22), (2097127, 21), (2097128, 21),
    (8388595, 23), (4194282, 22), (4194283, 22), (33554414, 25), (33554415, 25), (16777204, 24), (16777205, 24),
    (67108842, 26), (8388596, 23), (67108843, 26), (134217702, 27), (67108844, 26), (67108845, 26), (134217703, 27),
    (134217704, 27), (134217705, 27), (134217706, 27), (134217707, 27), (268435454, 28), (134217708, 27),
    (134217709, 27), (134217710, 27), (134217711, 27), (134217712, 27), (67108846, 26), (1073741823, 30),
]

StaticTable = [
    (":authority", ""), (":method", "GET"), (":method", "POST"), (":path", "/"), (":path", "/index.html"),
    (":scheme", "http"), (":scheme", "https"), (":status", "200"), (":status", "204"), (":status", "206"),
    (":status", "304"), (":status", "400"), (":status", "404"), (":status", "500"), ("accept-charset", ""),
    ("accept-encoding", "gzip, deflate"), ("accept-language", ""), ("accept-ranges", ""), ("accept", ""),
    ("access-control-allow-origin", ""), ("age", ""), ("allow", ""), ("authorization", ""), ("cache-control", ""),
    ("content-disposition", ""), ("content-encoding", ""), ("content-language", ""), ("content-length", ""),
    ("content-location", ""), ("content-range", ""), ("content-type", ""), ("cookie", ""), ("date", ""),
    ("etag", ""), ("expect", ""), ("expires", ""), ("from", ""), ("host", ""), ("if-match", ""),
    ("if-modified-since", ""), ("if-none-match", ""), ("if-range", ""), ("if-unmodified-since", ""),
    ("last-modified", ""), ("link", ""), ("location", ""), ("max-forwards", ""), ("proxy-authenticate", ""),
    ("proxy-authorization", ""), ("range", ""), ("referer", ""), ("refresh", ""), ("retry-after", ""),
    ("server", ""), ("set-cookie", ""), ("strict-transport-security", ""), ("transfer-encoding", ""),
    ("user-agent", ""), ("vary", ""), ("via", ""), ("www-authenticate", ""),
]

Compression = "COMPRESSION_ERROR"
ListLimit = "hpack.header_list_size"
InvalidField = "hpack.invalid_field"
HuffmanLimit = "http.huffman.limit"


def dehex(text):
    return bytes.fromhex("".join(text.split()))


def huffman_encode(data):
    bits, count, out = 0, 0, bytearray()
    for b in data:
        code, length = ReferenceCodes[b]
        bits, count = (bits << length) | code, count + length
        while count >= 8:
            count -= 8
            out.append((bits >> count) & 255)
        bits &= (1 << count) - 1
    if count:
        out.append(((bits << (8 - count)) | ((1 << (8 - count)) - 1)) & 255)
    return bytes(out)


Decoding = {(length, code): symbol for symbol, (code, length) in enumerate(ReferenceCodes)}


def huffman_decode(data):
    out, code, length = bytearray(), 0, 0
    for b in data:
        for shift in range(7, -1, -1):
            code, length = (code << 1) | ((b >> shift) & 1), length + 1
            symbol = Decoding.get((length, code))
            if symbol is not None:
                if symbol == 256:
                    raise ValueError("EOS")
                out.append(symbol)
                code, length = 0, 0
    if length > 7 or code != (1 << length) - 1:
        raise ValueError("padding")
    return bytes(out)


def encode_integer(pattern, prefix, value):
    mask = (1 << prefix) - 1
    if value < mask:
        return bytes([pattern | value])
    out, value = bytearray([pattern | mask]), value - mask
    while value >= 128:
        out.append(value % 128 + 128)
        value //= 128
    out.append(value)
    return bytes(out)


def raw_string(data):
    return encode_integer(0, 7, len(data)) + data


def huffman_string(data):
    coded = huffman_encode(data)
    return encode_integer(128, 7, len(coded)) + coded


class ReferenceDecoder:
    """An HPACK decoder for checking the module's encoder, written from RFC 7541 sections 5 and 6."""

    def __init__(self, size):
        self.size, self.table = size, []

    def integer(self, block, at, prefix):
        mask = (1 << prefix) - 1
        value, at = block[at] & mask, at + 1
        if value < mask:
            return value, at
        shift = 0
        while True:
            b = block[at]
            value, at, shift = value + ((b & 127) << shift), at + 1, shift + 7
            if not b & 128:
                return value, at

    def string(self, block, at):
        coded = block[at] & 128
        length, at = self.integer(block, at, 7)
        data = block[at:at + length]
        return (huffman_decode(data) if coded else data).decode(), at + length

    def entry(self, index):
        return StaticTable[index - 1] if index <= 61 else self.table[index - 62]

    def decode(self, block):
        fields, at = [], 0
        while at < len(block):
            b = block[at]
            if b & 128:
                index, at = self.integer(block, at, 7)
                fields.append(self.entry(index))
            elif b & 224 == 32:
                self.size, at = self.integer(block, at, 5)
                self.evict(0)
            else:
                indexing = b & 64
                index, at = self.integer(block, at, 6 if indexing else 4)
                if index:
                    name = self.entry(index)[0]
                else:
                    name, at = self.string(block, at)
                value, at = self.string(block, at)
                fields.append((name, value))
                if indexing:
                    size = len(name.encode()) + len(value.encode()) + 32
                    self.evict(size)
                    if size <= self.size:
                        self.table.insert(0, (name, value))
        return fields

    def evict(self, room):
        while self.table and sum(len(n.encode()) + len(v.encode()) + 32 for n, v in self.table) + room > self.size:
            self.table.pop()


def frames(parts):
    return b"".join(len(p).to_bytes(4, "big") + p for p in parts)


def unframe(data):
    parts, at = [], 0
    while at + 4 <= len(data):
        length = int.from_bytes(data[at:at + 4], "big")
        parts.append(data[at + 4:at + 4 + length])
        at += 4 + length
    return parts


def field_list(fields):
    return frames([part.encode() for field in fields for part in field])


def ok_line(fields, used=None, limit=None, table=None):
    text = "ok" + "".join(f" {n.encode().hex()}:{v.encode().hex()}" for n, v in fields)
    if used is not None:
        text += f" | {used}/{limit}" + "".join(f" {n.encode().hex()}:{v.encode().hex()}" for n, v in table)
    return text


def table_size(table):
    return sum(len(n.encode()) + len(v.encode()) + 32 for n, v in table)


class Run:
    def __init__(self, work):
        self.work, self.lines, self.checks = work, [], []

    def add(self, operation, data, arguments, check, name):
        index = len(self.lines)
        source, target = f"{index:04d}.in", self.work / f"{index:04d}.out"
        (self.work / source).write_bytes(data)
        self.lines.append(" ".join([operation, source, target.name, *map(str, arguments)]))
        self.checks.append((name, target, check))

    def execute(self, neura, image):
        manifest = self.work / "manifest.txt"
        manifest.write_text("\n".join(self.lines) + "\n")
        result = subprocess.run([str(pathlib.Path(neura).resolve()), "run", "--max-steps", str(MaxSteps),
                                 str(pathlib.Path(image).resolve()), "--", manifest.name],
                                capture_output=True, text=True, timeout=3600, cwd=self.work)
        if result.returncode != 0 or result.stdout.strip() != f"ran {len(self.lines)}":
            sys.exit(f"harness failed ({result.returncode}): {result.stdout}{result.stderr}")
        failures = 0
        for name, target, check in self.checks:
            error_file = pathlib.Path(str(target) + ".error")
            output = target.read_bytes() if target.exists() else None
            error = error_file.read_text() if error_file.exists() else None
            problem = check(output, error)
            if problem:
                failures += 1
                print(f"FAIL {name}: {problem}")
        print(f"{len(self.checks) - failures} of {len(self.checks)} checks passed")
        return failures


def expect_bytes(want):
    def check(output, error):
        if error is not None:
            return f"failed: {error}"
        return None if output == want else f"got {output.hex() if output else output}, want {want.hex()}"
    return check


def expect_error(prefix):
    def check(output, error):
        if error is None:
            return f"succeeded with {output.hex()}, want {prefix}"
        return None if error.startswith(prefix) else f"got {error!r}, want {prefix}"
    return check


def expect_lines(want):
    def check(output, error):
        if error is not None:
            return f"failed: {error}"
        got = output.decode().splitlines()
        return None if got == want else f"got {got}, want {want}"
    return check


def check_tables(source):
    """The module's tables against Appendix B: the same lengths and codes, a canonical and complete code, and
    decoding tables consistent with them. Returns the number of failures."""
    text = (source / "stdlib/std/net/http/internal/huffman.nra").read_text()

    def table(name):
        found = re.search(r"let " + name + r" = func -> List<int> => new\(\[(.*?)\]\);", text, re.S)
        if found is None:
            raise SystemExit(f"huffman.nra: no table '{name}' of the form 'let {name} = func -> List<int> => new([...]);'")
        return [int(x) for x in re.findall(r"\d+", found.group(1))]

    lengths, codes, counts, symbols = table("lengths"), table("codes"), table("counts"), table("symbols")
    problems = []
    if lengths != [length for _, length in ReferenceCodes]:
        problems.append("lengths differ from Appendix B")
    if codes != [code for code, _ in ReferenceCodes]:
        problems.append("codes differ from Appendix B")
    if sum(2 ** (30 - length) for length in lengths) != 2 ** 30:
        problems.append("the code is not complete (Kraft sum is not 1)")
    ordered = sorted(range(257), key=lambda s: (lengths[s], s))
    code, previous = 0, lengths[ordered[0]]
    for i, symbol in enumerate(ordered):
        if i:
            code, previous = (code + 1) << (lengths[symbol] - previous), lengths[symbol]
        if code != codes[symbol]:
            problems.append(f"symbol {symbol} is not canonical")
    if counts != [lengths.count(n) for n in range(31)]:
        problems.append("counts disagree with lengths")
    if symbols != ordered:
        problems.append("symbols are not in code order")
    for problem in problems:
        print(f"FAIL Huffman tables: {problem}")
    print(f"Huffman tables: {'ok' if not problems else 'FAILED'}")
    return len(problems)


def rfc_series(run, name, size, blocks):
    """A series of Appendix C blocks decoded by one decoder, with the expected fields, table and size."""
    lines = [ok_line(fields, used, size, table) for _, fields, table, used in blocks]
    for _, _, table, used in blocks:
        assert table_size(table) == used
    run.add("hpack-decode", frames([dehex(block) for block, _, _, _ in blocks]), [size, 16384],
            expect_lines(lines), name)


def add_rfc(run):
    run.add("hpack-decode", frames([dehex("400a 6375 7374 6f6d 2d6b 6579 0d63 7573 746f 6d2d 6865 6164 6572")]),
            [4096, 16384], expect_lines([ok_line([("custom-key", "custom-header")], 55, 4096,
                                                 [("custom-key", "custom-header")])]), "C.2.1")
    run.add("hpack-decode", frames([dehex("040c 2f73 616d 706c 652f 7061 7468")]), [4096, 16384],
            expect_lines([ok_line([(":path", "/sample/path")], 0, 4096, [])]), "C.2.2")
    run.add("hpack-decode", frames([dehex("1008 7061 7373 776f 7264 0673 6563 7265 74")]), [4096, 16384],
            expect_lines([ok_line([("password", "secret")], 0, 4096, [])]), "C.2.3")
    run.add("hpack-decode", frames([b"\x82"]), [4096, 16384],
            expect_lines([ok_line([(":method", "GET")], 0, 4096, [])]), "C.2.4")
    request1 = [(":method", "GET"), (":scheme", "http"), (":path", "/"), (":authority", "www.example.com")]
    request2 = request1 + [("cache-control", "no-cache")]
    request3 = [(":method", "GET"), (":scheme", "https"), (":path", "/index.html"),
                (":authority", "www.example.com"), ("custom-key", "custom-value")]
    table1 = [(":authority", "www.example.com")]
    table2 = [("cache-control", "no-cache")] + table1
    table3 = [("custom-key", "custom-value")] + table2
    rfc_series(run, "C.3 requests", 4096, [
        ("8286 8441 0f77 7777 2e65 7861 6d70 6c65 2e63 6f6d", request1, table1, 57),
        ("8286 84be 5808 6e6f 2d63 6163 6865", request2, table2, 110),
        ("8287 85bf 400a 6375 7374 6f6d 2d6b 6579 0c63 7573 746f 6d2d 7661 6c75 65", request3, table3, 164)])
    rfc_series(run, "C.4 requests with Huffman", 4096, [
        ("8286 8441 8cf1 e3c2 e5f2 3a6b a0ab 90f4 ff", request1, table1, 57),
        ("8286 84be 5886 a8eb 1064 9cbf", request2, table2, 110),
        ("8287 85bf 4088 25a8 49e9 5ba9 7d7f 8925 a849 e95b b8e8 b4bf", request3, table3, 164)])
    date1, date2 = "Mon, 21 Oct 2013 20:13:21 GMT", "Mon, 21 Oct 2013 20:13:22 GMT"
    location = "https://www.example.com"
    cookie = "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1"
    response1 = [(":status", "302"), ("cache-control", "private"), ("date", date1), ("location", location)]
    response2 = [(":status", "307")] + response1[1:]
    response3 = [(":status", "200"), ("cache-control", "private"), ("date", date2), ("location", location),
                 ("content-encoding", "gzip"), ("set-cookie", cookie)]
    rtable1 = list(reversed(response1))
    rtable2 = [(":status", "307")] + rtable1[:3]
    rtable3 = [("set-cookie", cookie), ("content-encoding", "gzip"), ("date", date2)]
    rfc_series(run, "C.5 responses", 256, [
        ("4803 3330 3258 0770 7269 7661 7465 611d 4d6f 6e2c 2032 3120 4f63 7420 3230 3133 2032 303a 3133 3a32"
         " 3120 474d 546e 1768 7474 7073 3a2f 2f77 7777 2e65 7861 6d70 6c65 2e63 6f6d", response1, rtable1, 222),
        ("4803 3330 37c1 c0bf", response2, rtable2, 222),
        ("88c1 611d 4d6f 6e2c 2032 3120 4f63 7420 3230 3133 2032 303a 3133 3a32 3220 474d 54c0 5a04 677a 6970"
         " 7738 666f 6f3d 4153 444a 4b48 514b 425a 584f 5157 454f 5049 5541 5851 5745 4f49 553b 206d 6178 2d61"
         " 6765 3d33 3630 303b 2076 6572 7369 6f6e 3d31", response3, rtable3, 215)])
    rfc_series(run, "C.6 responses with Huffman", 256, [
        ("4882 6402 5885 aec3 771a 4b61 96d0 7abe 9410 54d4 44a8 2005 9504 0b81 66e0 82a6 2d1b ff6e 919d 29ad"
         " 1718 63c7 8f0b 97c8 e9ae 82ae 43d3", response1, rtable1, 222),
        ("4883 640e ffc1 c0bf", response2, rtable2, 222),
        ("88c1 6196 d07a be94 1054 d444 a820 0595 040b 8166 e084 a62d 1bff c05a 839b d9ab 77ad 94e7 821d d7f2"
         " e6c7 b335 dfdf cd5b 3960 d5af 2708 7f36 72c1 ab27 0fb5 291f 9587 3160 65c0 03ed 4ee5 b106 3d50 07",
         response3, rtable3, 215)])


def add_huffman(run, rng):
    for text, coded in [("www.example.com", "f1e3 c2e5 f23a 6ba0 ab90 f4ff"), ("no-cache", "a8eb 1064 9cbf"),
                        ("custom-key", "25a8 49e9 5ba9 7d7f"), ("custom-value", "25a8 49e9 5bb8 e8b4 bf"),
                        ("private", "aec3 771a 4b"), ("", "")]:
        run.add("huff-encode", text.encode(), [], expect_bytes(dehex(coded)), f"Huffman encode {text!r}")
        run.add("huff-decode", dehex(coded), [100], expect_bytes(text.encode()), f"Huffman decode {text!r}")
    every = bytes(range(256))
    run.add("huff-encode", every, [], expect_bytes(huffman_encode(every)), "Huffman encode of every octet")
    run.add("huff-decode", huffman_encode(every), [256], expect_bytes(every), "Huffman decode of every octet")
    for i in range(60):
        data = bytes(rng.randrange(256) if i % 2 else rng.choice(b"abcdefghij-/0123456789 :")
                     for _ in range(rng.randrange(1, 300)))
        run.add("huff-encode", data, [], expect_bytes(huffman_encode(data)), f"Huffman encode random {i}")
        run.add("huff-decode", huffman_encode(data), [len(data)], expect_bytes(data), f"Huffman decode random {i}")
    # Section 5.2: padding over 7 bits, padding that is not all ones, and EOS.
    for data, why in [(b"\xff", "8 bits of padding"), (b"\x1f\xff", "'a' and 11 bits of padding"),
                      (b"\x1f\xff\xff", "'a' and 19 bits of padding"), (b"\xff\x9f\xff\xff\xff", "29 bits"),
                      (b"R\xbc0\xff\xff\xff\xff", "padding that ends on a partial symbol")]:
        run.add("huff-decode", data, [100], expect_error("encoding "), f"Huffman padding over 7 bits: {why}")
    run.add("huff-decode", b"\x00", [100], expect_error("encoding 0 Huffman padding is not all ones"),
            "Huffman padding of zeros")
    run.add("huff-decode", b"\x1e", [100], expect_error("encoding 0 Huffman padding is not all ones"),
            "Huffman padding 110")
    run.add("huff-decode", b"\xff\xff\xff\xff\xfc", [100], expect_error("encoding 3 EOS symbol"), "Huffman EOS")
    run.add("huff-decode", huffman_encode(b"aaaaa"), [100], expect_bytes(b"aaaaa"), "Huffman with 7 bits of padding")
    # The limit applies to the decoded octets: "0" is 5 bits, so 2 octets code 3 of them.
    run.add("huff-decode", b"\x00\x01", [2], expect_error("custom " + HuffmanLimit), "Huffman over the limit")
    run.add("huff-decode", huffman_encode(b"000"), [3], expect_bytes(b"000"), "Huffman at the limit")


def add_errors(run):
    def compression(block, name, size=4096):
        run.add("hpack-decode", frames([block]), [size, 16384], expect_lines(["error " + Compression]), name)

    compression(b"\x80", "index 0")
    compression(b"\xbe", "index 62 with an empty table")
    compression(b"\x7f\x00\x01x", "name index past the tables")
    compression(b"\xff", "truncated integer")
    compression(b"\xff\x80\x80\x80\x80\x80\x01", "integer longer than 5 octets")
    compression(b"\xff\xff\xff\xff\xff\x0f", "integer above 2^31-1")
    compression(b"\x40\x05ab", "string longer than the block")
    compression(b"\x40", "missing name")
    compression(b"\x40\x01a", "missing value")
    compression(b"\x40\x81\x1f\x81\xff", "padding over 7 bits in a field value")
    compression(b"\x40\x81\x1f\x81\x00", "padding of zeros in a field value")
    compression(b"\x40\x81\x1f\x85\xff\xff\xff\xff\xfc", "EOS in a field value")
    compression(encode_integer(32, 5, 4097), "size update above the advertised size")
    compression(encode_integer(32, 5, 257), "size update above an advertised 256", 256)
    compression(b"\x82\x20", "size update after the first field")
    compression(b"\x82\x3f\xe1\x1f", "size update to 4096 after the first field")
    run.add("hpack-decode", frames([b"\x20" + encode_integer(32, 5, 4096) + b"\x82"]), [4096, 16384],
            expect_lines([ok_line([(":method", "GET")], 0, 4096, [])]), "two size updates at the start of a block")
    # A size update that shrinks the table evicts; a later one cannot exceed the advertised size.
    entry = b"\x40" + raw_string(b"aaaa") + raw_string(b"bbbb")
    run.add("hpack-decode", frames([entry, b"\x20", encode_integer(32, 5, 100) + b"\x82"]), [4096, 16384],
            expect_lines([ok_line([("aaaa", "bbbb")], 40, 4096, [("aaaa", "bbbb")]), ok_line([], 0, 0, []),
                          ok_line([(":method", "GET")], 0, 100, [])]), "size update to 0 empties the table")
    run.add("hpack-decode", frames([b""]), [4096, 16384], expect_lines([ok_line([], 0, 4096, [])]), "empty block")


def add_limits(run):
    # 100 + 100 + 32 octets per field: the third field passes a 600-octet limit.
    field = b"\x40" + raw_string(b"n" * 100) + raw_string(b"v" * 100)
    entry = [("n" * 100, "v" * 100)]
    run.add("hpack-decode", frames([field * 2, field * 3, b"\xbe"]), [4096, 600],
            expect_lines([ok_line(entry * 2, 464, 4096, entry * 2), "error " + ListLimit,
                          ok_line(entry, 1160, 4096, entry * 5)]),
            "header list limit, with the table kept in step")
    run.add("hpack-decode", frames([field * 2]), [4096, 464],
            expect_lines([ok_line(entry * 2, 464, 4096, entry * 2)]), "header list exactly at the limit")
    # A Huffman value that decodes past the string limit (the larger of the list limit and the table size) is
    # not kept, and inserting it empties the table.
    big = b"\x40" + raw_string(b"k") + huffman_string(b"0" * 400)
    small = b"\x40" + raw_string(b"a") + raw_string(b"b")
    run.add("hpack-decode", frames([small, big, b"\xbe"]), [256, 300],
            expect_lines([ok_line([("a", "b")], 34, 256, [("a", "b")]), "error " + ListLimit,
                          "error " + Compression]),
            "an oversized Huffman value empties the table")
    run.add("hpack-decode", frames([b"\x00" + raw_string(b"k") + huffman_string(b"0" * 400), b"\x82"]), [256, 300],
            expect_lines(["error " + ListLimit, ok_line([(":method", "GET")], 0, 256, [])]),
            "an oversized Huffman value without indexing")
    # A value that is not UTF-8 fails its block, stays in the table as unusable, and later blocks that use it fail.
    bad = b"\x40" + raw_string(b"x") + raw_string(b"\xff")
    run.add("hpack-decode", frames([bad, b"\xbe", b"\x82"]), [4096, 16384],
            expect_lines(["error " + InvalidField, "error " + InvalidField,
                          ok_line([(":method", "GET")], 34, 4096, [("x", "")])]),
            "a value that is not UTF-8")
    # A later field that uses only the good name of that entry decodes, and the table's sizes stay those received.
    run.add("hpack-decode", frames([bad, b"\x7e" + raw_string(b"ok")]), [4096, 16384],
            expect_lines(["error " + InvalidField, ok_line([("x", "ok")], 69, 4096, [("x", "ok"), ("x", "")])]),
            "a field that uses the good name of an entry with a bad value")


def add_encoder(run, rng, nghttp2):
    blocks = [
        [(":method", "GET"), (":scheme", "https"), (":path", "/"), (":authority", "example.test")],
        [(":status", "200"), ("content-type", "application/grpc"), ("grpc-status", "0")],
        [("authorization", "Bearer abc"), ("cookie", "a=b"), ("set-cookie", "c=d"), ("x-empty", "")],
        [("accept-encoding", "gzip, deflate"), ("user-agent", "neura/0.3.1"), ("x-long", "y" * 300)],
    ]
    alphabet = "abcdefghijklmnopqrstuvwxyz0123456789-_./:;=, "
    for _ in range(20):
        fields = []
        for _ in range(rng.randrange(0, 12)):
            if rng.random() < 0.3:
                fields.append(rng.choice(StaticTable))
            else:
                name = rng.choice([n for n, _ in StaticTable] + ["x-" + "".join(rng.choice(alphabet[:26])
                                                                              for _ in range(rng.randrange(1, 9)))])
                fields.append((name, "".join(rng.choice(alphabet) for _ in range(rng.randrange(0, 60)))))
        blocks.append(fields)

    def decoded_by_reference(output, error):
        if error is not None:
            return f"failed: {error}"
        parts = unframe(output)
        if len(parts) != len(blocks):
            return f"{len(parts)} blocks"
        if not parts[0].startswith(b"\x20") or any(p.startswith(b"\x20") for p in parts[1:]):
            return "the size update to 0 is not exactly at the start of the first block"
        if parts[0][1:2] != b"\x82" or parts[1][0:1] != b"\x88":
            return "a static field was not sent as an index"
        if [p[0] & 0xf0 for p in [parts[2]]] != [0x10]:
            return "authorization was not a never-indexed literal"
        decoder = ReferenceDecoder(4096)
        for i, (part, fields) in enumerate(zip(parts, blocks)):
            try:
                got = decoder.decode(part)
            except Exception as problem:  # noqa: BLE001 - any failure is a finding
                return f"block {i}: {problem}"
            if got != fields:
                return f"block {i}: decoded {got}, want {fields}"
        if decoder.table:
            return "the encoder inserted into the table"
        return None

    run.add("hpack-encode", frames([field_list(b) for b in blocks]), [], decoded_by_reference,
            "encoder output decoded by the reference decoder")
    # second_pass decodes the encoder's output with the module and with nghttp2.
    run.blocks_for_roundtrip = blocks
    if nghttp2:
        # nghttp2 encodes each list on its own; the module decodes them with one table of 4,096 octets.
        run.add("nghttp2-encode", frames([field_list(b) for b in blocks]), [], lambda output, error:
                None if error is None else f"failed: {error}", "nghttp2 encodes the lists")


def second_pass(run, work, neura, image, nghttp2):
    """Decodes the encoder's blocks with the module's decoder and with nghttp2, and nghttp2's blocks with the
    module's decoder."""
    blocks = run.blocks_for_roundtrip
    encoded, nghttp2_encoded = None, None
    for name, target, _ in run.checks:
        if name == "encoder output decoded by the reference decoder":
            encoded = target.read_bytes()
        if name == "nghttp2 encodes the lists":
            nghttp2_encoded = target.read_bytes()
    work.mkdir(parents=True, exist_ok=True)
    second = Run(work)
    second.add("hpack-decode", encoded, [4096, 65536],
               expect_lines([ok_line(b, 0, 0, []) for b in blocks]),
               "encoder output decoded by the module")
    if nghttp2:
        second.add("nghttp2-decode", encoded, [],
                   expect_lines([ok_line(b) for b in blocks]), "encoder output decoded by nghttp2")
        second.add("hpack-decode", nghttp2_encoded, [4096, 65536],
                   lambda output, error: fields_only(output, error, blocks), "nghttp2 output decoded by the module")
    return second.execute(neura, image)


def fields_only(output, error, blocks):
    if error is not None:
        return f"failed: {error}"
    got = [line.split(" | ")[0] for line in output.decode().splitlines()]
    want = [ok_line(b) for b in blocks]
    return None if got == want else f"got {got}, want {want}"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--source", required=True)
    args = parser.parse_args()
    work = pathlib.Path(args.work)
    work.mkdir(parents=True, exist_ok=True)
    failures = check_tables(pathlib.Path(args.source))

    probe = Run(work / "probe")
    (work / "probe").mkdir(exist_ok=True)
    probe.add("nghttp2-decode", frames([b"\x82"]), [], lambda output, error: None, "probe")
    probe.execute(args.neura, args.image)
    nghttp2 = (work / "probe" / "0000.out").read_text().strip() != "error unsupported"
    print(f"nghttp2 cross-checks: {'on' if nghttp2 else 'skipped (the runtime has no HTTP/2)'}")

    rng = random.Random(7541)
    run = Run(work)
    add_rfc(run)
    add_huffman(run, rng)
    add_errors(run)
    add_limits(run)
    add_encoder(run, rng, nghttp2)
    failures += run.execute(args.neura, args.image)
    failures += second_pass(run, work / "second", args.neura, args.image, nghttp2)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
