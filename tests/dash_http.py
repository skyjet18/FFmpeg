"""Loopback tests for DASH recovery/startup/ranges, HLS discontinuities and CENC key requests."""

import argparse
import base64
from collections import Counter
import http.server
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import threading
import time
from urllib.parse import parse_qs, urlsplit
import xml.etree.ElementTree as ET


def ffmpeg_run(*arguments):
    """ffmpeg that may fail: (return code, stdout, stderr)."""
    result = subprocess.run(arguments, capture_output=True, timeout=60)
    return result.returncode, result.stdout.decode(), result.stderr.decode(errors="replace")


def crc_streams(output):
    """framecrc output -> {stream: [(size, crc), ...]}"""
    streams = {}
    for line in output.splitlines():
        if line.startswith("#") or not line.strip():
            continue
        fields = [field.strip() for field in line.split(",")]
        streams.setdefault(int(fields[0]), []).append((int(fields[4]), fields[5]))
    return streams


def pssh_boxes(data):
    """whole pssh boxes -> [(system id hex, KIDs hex or None, data)]"""
    boxes, pos = [], 0
    while pos + 8 <= len(data):
        size = int.from_bytes(data[pos:pos + 4], "big")
        assert data[pos + 4:pos + 8] == b"pssh" and size >= 32, data
        box = data[pos:pos + size]
        version, kids, at = box[8], None, 28
        if version:
            count = int.from_bytes(box[28:32], "big")
            kids = [box[32 + 16 * i:48 + 16 * i].hex() for i in range(count)]
            at = 32 + 16 * count
        length = int.from_bytes(box[at:at + 4], "big")
        boxes.append((box[12:28].hex(), kids, box[at + 4:at + 4 + length]))
        pos += size
    assert pos == len(data), data
    return boxes


def pssh_box(system, payload, kids=None):
    body = (b"\x01\x00\x00\x00" if kids else b"\x00\x00\x00\x00") + bytes.fromhex(system)
    if kids:
        body += len(kids).to_bytes(4, "big") + b"".join(bytes.fromhex(kid) for kid in kids)
    body += len(payload).to_bytes(4, "big") + payload
    return (len(body) + 8).to_bytes(4, "big") + b"pssh" + body


def check_cenc_key_request(ffmpeg, top):
    """decryption_key_url (mov) and cenc_decryption_key_url (DASH, HLS): the
    key of every KID is requested once, through the outer context."""
    root = top / "cenc"
    root.mkdir()
    widevine = "edef8ba979d64acea3c827dcd51d21ed"
    playready = "9a04f07998404286ab92e65be0885f95"
    kid_a, key_a = "00112233445566778899aabbccddeeff", "0f1e2d3c4b5a69788796a5b4c3d2e1f0"
    kid_b, key_b = "ffeeddccbbaa99887766554433221100", "a0b1c2d3e4f5061728394a5b6c7d8e9f"
    kid_t = "1234567890abcdef1234567890abcdef"  # the second track of the MP4
    pcm = root / "input.pcm"
    pcm.write_bytes(bytes((i * 7919 + (i >> 9) * 31) & 0xFF for i in range(48000 * 4 * 3)))
    clear = {}
    for name, rate in (("a", "64k"), ("b", "96k")):
        clear[name] = root / f"clear-{name}.mp4"
        run(ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2", "-i", str(pcm),
            "-c:a", "aac", "-b:a", rate, str(clear[name]))
    reference = {name: crc_streams(run(ffmpeg, "-i", str(path), "-c", "copy", "-f", "framecrc", "-"))[0]
                 for name, path in clear.items()}

    # one DASH representation (and HLS playlist) per key: the dash muxer
    # encrypts all its representations with the same key
    ns = {"d": "urn:mpeg:dash:schema:mpd:2011", "cenc": "urn:mpeg:cenc:2013"}
    ET.register_namespace("", ns["d"])
    ET.register_namespace("cenc", ns["cenc"])
    representations = []
    for name, source, kid, key in (("a", "a", kid_a, key_a), ("b", "b", kid_b, key_b),
                                   ("c", "b", kid_a, key_a)):
        directory = root / name
        directory.mkdir()
        run(ffmpeg, "-y", "-i", str(clear[source]), "-c", "copy", "-f", "dash",
            "-seg_duration", "1", "-use_template", "1", "-use_timeline", "1",
            "-init_seg_name", "init.m4s", "-media_seg_name", "seg-$Number%05d$.m4s",
            "-format_options", f"encryption_scheme=cenc-aes-ctr:encryption_key={key}:encryption_kid={kid}",
            "-hls_playlist", "1", str(directory / "stream.mpd"))
        mpd = ET.parse(directory / "stream.mpd").getroot()
        adaptation = mpd.find(".//d:AdaptationSet", ns)
        representation = adaptation.find("d:Representation", ns)
        template = representation.find("d:SegmentTemplate", ns)
        if template is None:
            template = adaptation.find("d:SegmentTemplate", ns)
            representation.append(template)
        template.set("initialization", f"{name}/" + template.get("initialization"))
        template.set("media", f"{name}/" + template.get("media"))
        representation.set("id", name)
        representations.append((mpd, adaptation, representation))
    mpd, adaptation, _ = representations[0]
    for child in list(adaptation):
        if child.tag != f"{{{ns['d']}}}Representation":
            adaptation.remove(child)
    wv_box = pssh_box(widevine, b"ep3 test, any KID")
    pr_box = pssh_box(playready, b"ep3 test, only B", [kid_b])
    protection = ET.Element(f"{{{ns['d']}}}ContentProtection",
                            schemeIdUri=f"urn:uuid:{widevine}")
    ET.SubElement(protection, f"{{{ns['cenc']}}}pssh").text = "\n  " + base64.b64encode(wv_box).decode() + "\n"
    adaptation.insert(0, protection)
    for _, _, representation in representations[1:]:
        adaptation.append(representation)
    protection = ET.Element(f"{{{ns['d']}}}ContentProtection",
                            schemeIdUri=f"urn:uuid:{playready}")
    ET.SubElement(protection, f"{{{ns['cenc']}}}pssh").text = base64.b64encode(pr_box).decode()
    representations[1][2].insert(0, protection)
    (root / "keys.mpd").write_bytes(ET.tostring(mpd))

    # MP4 with two tracks: encrypted with one key, the KID of the second
    # track changed afterwards, so that each track has its own KID. Read
    # over http: the protocol whitelist of a local file ("file,crypto,data")
    # would not let the key request out.
    two = root / "two.mp4"
    run(ffmpeg, "-y", "-i", str(clear["a"]), "-i", str(clear["b"]), "-map", "0", "-map", "1",
        "-c", "copy", "-encryption_scheme", "cenc-aes-ctr", "-encryption_key", key_a,
        "-encryption_kid", kid_a, str(two))
    data = bytearray(two.read_bytes())
    tenc = [m.start() for m in re.finditer(b"tenc", data)]
    assert len(tenc) == 2, tenc
    assert data[tenc[1] + 12:tenc[1] + 28] == bytes.fromhex(kid_a)
    data[tenc[1] + 12:tenc[1] + 28] = bytes.fromhex(kid_t)
    two.write_bytes(bytes(data))

    answers = {}
    requests = []
    key_paths = []

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            url = urlsplit(self.path)
            status, payload = 200, b""
            redirects = {"/redirect.mpd": "/nested/keys.mpd",
                         "/redirect-master.m3u8": "/nested/master.m3u8",
                         "/redirect-media.m3u8": "/b/tagged.m3u8"}
            if url.path in redirects:
                self.send_response(302)
                self.send_header("Location", redirects[url.path])
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if url.path in ("/key", "/nested/key", "/b/key"):
                query = parse_qs(url.query, keep_blank_values=True)
                kid = query["kid"][0]
                pssh = base64.b64decode(query["pssh"][0]) if query.get("pssh", [""])[0] else b""
                requests.append((kid, query.get("type", [None])[0], pssh))
                key_paths.append(url.path)
                answer = answers.get(kid, 404)
                if isinstance(answer, list):  # one answer per request, the last one stays
                    answer = answer.pop(0) if len(answer) > 1 else answer[0]
                if isinstance(answer, int):
                    status = answer
                else:
                    payload = answer
            else:
                file = root / url.path.lstrip("/")
                if file.is_file():
                    payload = file.read_bytes()
                else:
                    status = 404
            match = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range") or "")
            if status == 200 and match:
                total = len(payload)
                start = int(match[1])
                end = min(int(match[2]) if match[2] else total - 1, total - 1)
                payload, status = payload[start:end + 1], 206
            self.send_response(status)
            if status == 206:
                self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    key_url = base + "/key?kid={kid}&type={type}&pssh={pssh}"

    def read(*options):
        requests.clear()
        code, output, log = ffmpeg_run(ffmpeg, "-hide_banner", *options, "-map", "0",
                                       "-c", "copy", "-f", "framecrc", "-")
        return code, crc_streams(output), log

    def decrypted(packets, name):
        """all packets are clear packets of that source, at most two missing"""
        return set(packets) <= set(reference[name]) and len(packets) >= len(reference[name]) - 2

    try:
        # without a key the packets stay encrypted (the test media is encrypted)
        _, streams, log = read("-i", base + "/keys.mpd")
        assert len(streams) == 3 and not requests, (streams.keys(), requests, log)
        assert all(len(set(packets) & set(reference["a"] + reference["b"])) < 3
                   for packets in streams.values()), log

        # DASH: three representations, two KIDs; the key of A as hex, the
        # one of B as 16 bytes
        answers.update({kid_a: (" " + key_a.upper() + "\r\n").encode(), kid_b: bytes.fromhex(key_b)})
        code, streams, log = read("-cenc_decryption_key_url", key_url, "-i", base + "/keys.mpd")
        assert code == 0, log
        assert len(streams) == 3, (streams.keys(), log)
        assert decrypted(streams[0], "a") and decrypted(streams[1], "b") and decrypted(streams[2], "b"), log
        assert sorted(kid for kid, _, _ in requests) == sorted([kid_a, kid_b]), requests
        for kid, kind, pssh in requests:
            assert kind == "audio", requests
            boxes = pssh_boxes(pssh)
            if kid == kid_a:
                assert boxes == [(widevine, None, b"ep3 test, any KID")], boxes
            else:
                assert boxes == [(widevine, None, b"ep3 test, any KID"),
                                 (playready, [kid_b], b"ep3 test, only B")], boxes
        print("PASS CENC key request, DASH: one request per KID for three representations, "
              "hex and binary answers, MPD pssh boxes per KID")

        nested = root / "nested"
        nested.mkdir()
        nested_mpd = ET.fromstring(ET.tostring(mpd))
        for template in nested_mpd.findall(".//d:SegmentTemplate", ns):
            for attribute in ("initialization", "media"):
                template.set(attribute, "../" + template.get(attribute))
        manifest_key = ET.SubElement(nested_mpd, f"{{{ns['d']}}}cenc_decryption_key_url")
        query = "?kid={kid}&type={type}&pssh={pssh}"
        for template, manifest_path, expected_path in (
            ("key" + query, "/nested/keys.mpd?token=manifest", "/nested/key"),
            ("../key" + query, "/nested/keys.mpd", "/key"),
            ("/key" + query, "/nested/keys.mpd", "/key"),
            (key_url, "/nested/keys.mpd", "/key"),
            (f"//127.0.0.1:{server.server_port}/key" + query, "/nested/keys.mpd", "/key"),
            ("key" + query, "/redirect.mpd", "/nested/key"),
        ):
            manifest_key.text = template
            (nested / "keys.mpd").write_bytes(ET.tostring(nested_mpd))
            key_paths.clear()
            code, streams, log = read("-cenc_decryption_key_url", base + "/wrong-key",
                                      "-i", base + manifest_path)
            assert code == 0 and len(streams) == 3, (template, log)
            assert decrypted(streams[0], "a") and decrypted(streams[1], "b") and decrypted(streams[2], "b"), log
            assert key_paths == [expected_path, expected_path], (template, key_paths, log)
            assert sorted(kid for kid, _, _ in requests) == sorted([kid_a, kid_b]), requests
        print("PASS DASH manifest key URL: relative, absolute, and redirected manifest URLs")

        # Single-file periods like a clear intro followed by encrypted
        # content. Zero tenc KIDs make the MPD default_KID observable too.
        period_kids = [kid_a, kid_b, "0" * 32]
        period_boxes = [wv_box, pr_box, b""]
        periods_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                 profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                 mediaPresentationDuration="PT16S", minBufferTime="PT1S")
        ET.SubElement(periods_mpd, f"{{{ns['d']}}}cenc_decryption_key_url").text = key_url
        for index, name in enumerate(("clear-a", "a", "b", "c")):
            period = ET.SubElement(periods_mpd, f"{{{ns['d']}}}Period",
                                   id=str(index), start=f"PT{4 * index}S", duration="PT4S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="audio")
            representation = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                           id="audio", mimeType="audio/mp4", codecs="mp4a.40.2",
                                           bandwidth="64000", audioSamplingRate="48000")
            ET.SubElement(representation, f"{{{ns['d']}}}BaseURL").text = f"period-{index}.mp4"
            if not index:
                data = clear["a"].read_bytes()
            else:
                directory = root / name
                data = bytearray((directory / "init.m4s").read_bytes())
                tenc = [match.start() for match in re.finditer(b"tenc", data)]
                assert len(tenc) == 1 and b"pssh" not in data, tenc
                data[tenc[0] + 12:tenc[0] + 28] = bytes(16)
                data += b"".join(segment.read_bytes() for segment in sorted(directory.glob("seg-*.m4s")))
                if index < 3:
                    kid = period_kids[index - 1]
                    protection = ET.SubElement(adaptation, f"{{{ns['d']}}}ContentProtection",
                                               schemeIdUri="urn:mpeg:dash:mp4protection:2011",
                                               value="cenc")
                    protection.set(f"{{{ns['cenc']}}}default_KID",
                                   f"{kid[:8]}-{kid[8:12]}-{kid[12:16]}-{kid[16:20]}-{kid[20:]}")
                    protection = ET.SubElement(adaptation, f"{{{ns['d']}}}ContentProtection",
                                               schemeIdUri=f"urn:uuid:{widevine if index == 1 else playready}")
                    ET.SubElement(protection, f"{{{ns['cenc']}}}pssh").text = (
                        base64.b64encode(period_boxes[index - 1]).decode())
            (root / f"period-{index}.mp4").write_bytes(data)
        (root / "periods.mpd").write_bytes(ET.tostring(periods_mpd))
        answers["0" * 32] = key_a.encode()
        code, streams, log = read("-i", base + "/periods.mpd")
        assert code == 0 and len(streams) == 1, log
        assert requests == [(kid, "audio", box) for kid, box in zip(period_kids, period_boxes)], (requests, log)
        packets = streams[0]
        assert set(packets) <= set(reference["a"] + reference["b"]), log
        assert len(packets) >= 2 * (len(reference["a"]) + len(reference["b"])) - 8, log
        print("PASS DASH periods: clear-to-encrypted, PSSH/default KID replacement and clearing")

        code, streams, log = read("-ss", "4", "-i", base + "/periods.mpd", "-t", "2")
        assert code == 0 and len(streams) == 1 and streams[0], log
        assert set(streams[0]) <= set(reference["a"]), log
        assert requests == [(kid_a, "audio", wv_box)], (requests, log)
        print("PASS DASH periods: fresh-process seek receives the target period's PSSH and default KID")

        keyed_periods = ET.fromstring(ET.tostring(periods_mpd))
        keyed_periods.remove(keyed_periods.find("d:cenc_decryption_key_url", ns))
        keyed_reps = keyed_periods.findall(".//d:Representation", ns)
        keyed_reps[1].set("cenc_decryption_key", key_a)
        keyed_reps[2].set("cenc_decryption_keys", f"{'0' * 32}={key_b}")
        (root / "keyed-periods.mpd").write_bytes(ET.tostring(keyed_periods))
        code, streams, log = read("-cenc_decryption_key", key_a, "-i", base + "/keyed-periods.mpd")
        assert code == 0 and len(streams) == 1 and not requests, (requests, log)
        assert set(streams[0]) <= set(reference["a"] + reference["b"]), log
        assert len(streams[0]) >= len(packets) - 2, log

        keyed_reps[2].attrib.pop("cenc_decryption_keys")
        keyed_reps[3].set("cenc_decryption_key", key_a)
        (root / "keyed-periods.mpd").write_bytes(ET.tostring(keyed_periods))
        code, streams, log = read("-cenc_decryption_key", key_b, "-i", base + "/keyed-periods.mpd")
        assert code == 0 and len(streams) == 1 and not requests, (requests, log)
        assert set(streams[0]) <= set(reference["a"] + reference["b"]), log
        assert len(streams[0]) >= len(packets) - 2, log
        print("PASS DASH periods: per-period keys/key maps and global key fallback")

        # a KID without a key: a clear error; its packets come encrypted with
        # their encryption info, the other streams play on. A refused request
        # or an answer that is not a key is final (one request); a 404 is
        # asked again after 2 s (the read takes less, but leave room)
        for answer, message, most in ((404, f"No key for KID {kid_b} yet: ", 2),
                                      (403, f"No key for KID {kid_b}: ", 1),
                                      (b"not a key", f"No key for KID {kid_b}: the answer (9 bytes) is not a key", 1)):
            answers[kid_b] = answer
            requests.clear()
            code, output, log = ffmpeg_run(ffmpeg, "-hide_banner", "-cenc_decryption_key_url", key_url,
                                           "-i", base + "/keys.mpd", "-map", "0", "-c", "copy",
                                           "-f", "framecrc", "-")
            streams = crc_streams(output)
            assert code == 0, log
            assert message in log, log
            assert 1 <= log.count("No key for KID") <= most, log
            assert 1 <= [kid for kid, _, _ in requests].count(kid_b) <= most, requests
            assert [kid for kid, _, _ in requests].count(kid_a) <= 1, requests
            assert decrypted(streams[0], "a") and len(streams[1]) >= len(reference["b"]) - 2, log
            assert set(streams[1]).isdisjoint(reference["b"]), "stream without a key decrypted?"
            lines = [line for line in output.splitlines() if line.startswith("1,")]
            assert lines and all("Encryption info" in line for line in lines), lines[:3]
        answers[kid_b] = key_b.encode()
        print("PASS CENC key request, DASH: a KID without a key (404, 403, not a key): clear error, "
              "its packets stay encrypted with their encryption info, the others play")

        # a key service that fails for a while (503): the failure is not
        # kept, the KID is asked again after 2 s and the rest of the stream
        # is decrypted. Read in real time, the media is 3 s long.
        answers[kid_b] = [503, key_b.encode()]
        requests.clear()
        code, output, log = ffmpeg_run(ffmpeg, "-hide_banner", "-readrate", "1",
                                       "-readrate_initial_burst", "0",
                                       "-cenc_decryption_key_url", key_url,
                                       "-i", base + "/b/master.m3u8", "-map", "0", "-c", "copy",
                                       "-f", "framecrc", "-")
        packets = crc_streams(output).get(0, [])
        assert code == 0, log
        assert [kid for kid, _, _ in requests] == [kid_b, kid_b], (requests, log)
        assert f"No key for KID {kid_b} yet: " in log and "asking again in 2 s" in log, log
        assert packets and packets[0] not in reference["b"], "decrypted before the key?"
        assert set(packets[-10:]) <= set(reference["b"]), "not decrypted after the retry"
        answers[kid_b] = key_b.encode()
        print("PASS CENC key request, HLS fMP4: a 503 is not kept, the KID is asked again after 2 s "
              "and the rest of the stream is decrypted")

        # HLS fMP4 in CENC (no EXT-X-KEY, the KID is in the init segment)
        code, streams, log = read("-cenc_decryption_key_url", key_url, "-i", base + "/b/master.m3u8")
        assert code == 0, log
        assert len(streams) == 1 and decrypted(streams[0], "b"), (streams.keys(), log)
        assert [(kid, kind, pssh) for kid, kind, pssh in requests] == [(kid_b, "audio", b"")], requests
        print("PASS CENC key request, HLS fMP4: the key of the KID requested once")

        media = (root / "b" / "media_0.m3u8").read_text()
        for location, template, playlist_url, expected_path in (
            ("master", "key" + query, "/nested/master.m3u8?token=manifest", "/nested/key"),
            ("master", "../key" + query, "/nested/master.m3u8", "/key"),
            ("master", "/key" + query, "/nested/master.m3u8", "/key"),
            ("master", key_url, "/nested/master.m3u8", "/key"),
            ("master", f"//127.0.0.1:{server.server_port}/key" + query, "/nested/master.m3u8", "/key"),
            ("master", "key" + query, "/redirect-master.m3u8", "/nested/key"),
            ("media", "key" + query, "/b/tagged.m3u8", "/b/key"),
            ("media", "key" + query, "/nested/master.m3u8", "/b/key"),
            ("media", "key" + query, "/redirect-media.m3u8", "/b/key"),
            ("media", "", "/b/tagged.m3u8", "/key"),
        ):
            tag = f"#EXT-X-CENC-DECRYPTION-KEY-URL:{template}\n"
            master_tag = tag if location == "master" else ""
            media_tag = tag if location == "media" else ""
            (nested / "master.m3u8").write_text(
                f"#EXTM3U\n{master_tag}#EXT-X-STREAM-INF:BANDWIDTH=96000\n/b/tagged.m3u8\n")
            (root / "b" / "tagged.m3u8").write_text(
                media.replace("#EXTM3U\n", "#EXTM3U\n" + media_tag, 1))
            key_paths.clear()
            fallback = key_url if not template else base + "/wrong-key"
            code, streams, log = read("-cenc_decryption_key_url", fallback, "-i", base + playlist_url)
            assert code == 0 and len(streams) == 1 and decrypted(streams[0], "b"), (template, log)
            assert key_paths == [expected_path], (template, key_paths, log)
            assert requests == [(kid_b, "audio", b"")], requests
        print("PASS HLS playlist key URL: master/media, relative, absolute, redirects, and empty tag")

        # HLS with CENC key tags: the init segments have no KID (tenc all
        # zeros) and no pssh, the KEYID and the data: URIs of the tags are
        # what the request gets. z1 and z2 are the same source with another
        # key and the same init segment (no KID, same IV size); the
        # playlists use the one of z1 for both.
        for name, key in (("z1", key_a), ("z2", key_b)):
            directory = root / name
            directory.mkdir()
            run(ffmpeg, "-y", "-i", str(clear["b"]), "-c", "copy", "-f", "dash",
                "-seg_duration", "1", "-use_template", "1", "-use_timeline", "1",
                "-init_seg_name", "init.m4s", "-media_seg_name", "seg-$Number%05d$.m4s",
                "-format_options", f"encryption_scheme=cenc-aes-ctr:encryption_key={key}:"
                f"encryption_kid={'0' * 32}", "-hls_playlist", "1", str(directory / "stream.mpd"))
        segments, duration = [], None
        for line in (root / "z1" / "media_0.m3u8").read_text().splitlines():
            if line.startswith("#EXTINF:"):
                duration = line
            elif line and not line.startswith("#"):
                segments.append((duration, line))
        assert len(segments) >= 3, segments
        kid_1, kid_2 = "c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1", "c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2"
        wv_1, wv_2 = pssh_box(widevine, b"ep3 hls, key 1"), pssh_box(widevine, b"ep3 hls, key 2")
        pro = "<WRMHEADER/>".encode("utf-16-le")  # a PlayReady object, not a box

        def key_tags(method, kid, box, playready_object=None):
            tags = [f'#EXT-X-KEY:METHOD={method},KEYFORMAT="urn:uuid:edef8ba9-79d6-4ace-a3c8-27dcd51d21ed",'
                    f'KEYFORMATVERSIONS="1",KEYID=0x{kid.upper()},'
                    f'URI="data:text/plain;base64,{base64.b64encode(box).decode()}"']
            if playready_object:
                tags.append(f'#EXT-X-KEY:METHOD={method},KEYFORMAT="com.microsoft.playready",'
                            f'KEYFORMATVERSIONS="1",KEYID=0x{kid},URI="data:text/plain;charset=UTF-16;'
                            f'base64,{base64.b64encode(playready_object).decode()}"')
            # FairPlay next to them: not a key the hls demuxer could load
            tags.append('#EXT-X-KEY:METHOD=SAMPLE-AES,KEYFORMAT="com.apple.streamingkeydelivery",'
                        'KEYFORMATVERSIONS="1",URI="skd://ep3-test"')
            return tags

        def playlist(name, parts):
            """parts: (first segment index, directory, key tags)"""
            lines = ["#EXTM3U", "#EXT-X-VERSION:6", "#EXT-X-TARGETDURATION:2",
                     "#EXT-X-PLAYLIST-TYPE:VOD", '#EXT-X-MAP:URI="z1/init.m4s"']
            for index, (extinf, uri) in enumerate(segments):
                for first, directory, tags in parts:
                    if index == first:
                        lines += tags
                current = [directory for first, directory, _ in parts if first <= index][-1]
                lines += [extinf, f"{current}/{uri}"]
            (root / name).write_text("\n".join(lines + ["#EXT-X-ENDLIST", ""]))

        playlist("keytags.m3u8", [(0, "z1", key_tags("SAMPLE-AES-CTR", kid_1, wv_1, pro))])
        half = len(segments) // 2
        # the same tags repeated in front of every segment of the first key,
        # the second key named with SAMPLE-AES (cbcs) and a Widevine KEYFORMAT
        playlist("rotation.m3u8", [(i, "z1", key_tags("SAMPLE-AES-CTR", kid_1, wv_1)) for i in range(half)] +
                 [(half, "z2", key_tags("SAMPLE-AES", kid_2, wv_2))])
        answers.update({kid_1: key_a.encode(), kid_2: key_b.encode()})

        code, streams, log = read("-cenc_decryption_key_url", key_url, "-i", base + "/keytags.m3u8")
        assert code == 0, log
        assert len(streams) == 1 and decrypted(streams[0], "b"), (streams.keys(), log)
        assert [(kid, kind) for kid, kind, _ in requests] == [(kid_1, "audio")], requests
        playready_box = pssh_box(playready, pro)
        assert pssh_boxes(requests[0][2]) == pssh_boxes(wv_1 + playready_box), requests
        assert "skd://" not in log and "Unable to open key file" not in log, log
        print("PASS CENC key request, HLS key tags: KEYID for an init segment without KID, "
              "Widevine pssh and PlayReady object of the data: URIs, FairPlay tag ignored")

        code, streams, log = read("-cenc_decryption_key_url", key_url, "-i", base + "/rotation.m3u8")
        assert code == 0, log
        assert len(streams) == 1 and decrypted(streams[0], "b"), (streams.keys(), log)
        assert [(kid, kind, pssh_boxes(pssh)) for kid, kind, pssh in requests] == [
            (kid_1, "audio", pssh_boxes(wv_1)), (kid_2, "audio", pssh_boxes(wv_2))], requests
        print("PASS CENC key request, HLS key rotation: one request per KEYID with the pssh of its "
              "tags, the cipher keyed again at the change, SAMPLE-AES with a Widevine KEYFORMAT")

        # the same rotation with all segments as EXT-X-BYTERANGE parts of one
        # file: consecutive parts are read with one request, the part where
        # the key tags change must start a new one so that its KEYID applies
        data, ranges = b"", []
        for index, (extinf, uri) in enumerate(segments):
            part = (root / ("z1" if index < half else "z2") / uri).read_bytes()
            ranges.append((extinf, len(part), len(data)))
            data += part
        (root / "parts.m4s").write_bytes(data)
        lines = ["#EXTM3U", "#EXT-X-VERSION:6", "#EXT-X-TARGETDURATION:2",
                 "#EXT-X-PLAYLIST-TYPE:VOD", '#EXT-X-MAP:URI="z1/init.m4s"']
        for index, (extinf, size, offset) in enumerate(ranges):
            if index < half:
                lines += key_tags("SAMPLE-AES-CTR", kid_1, wv_1)
            elif index == half:
                lines += key_tags("SAMPLE-AES", kid_2, wv_2)
            lines += [extinf, f"#EXT-X-BYTERANGE:{size}@{offset}", "parts.m4s"]
        (root / "parts.m3u8").write_text("\n".join(lines + ["#EXT-X-ENDLIST", ""]))
        code, streams, log = read("-cenc_decryption_key_url", key_url, "-i", base + "/parts.m3u8")
        assert code == 0, log
        # before: one request for all parts, the second key never asked for
        assert [(kid, kind, pssh_boxes(pssh)) for kid, kind, pssh in requests] == [
            (kid_1, "audio", pssh_boxes(wv_1)), (kid_2, "audio", pssh_boxes(wv_2))], requests
        assert len(streams) == 1 and decrypted(streams[0], "b"), (streams.keys(), log)
        print("PASS CENC key request, HLS key rotation in BYTERANGE parts of one file: "
              "the KEYID of the second part set reaches the key request")

        # MP4 with a KID per track; decryption_keys is asked first
        answers[kid_t] = key_a.encode()
        code, streams, log = read("-decryption_key_url", key_url, "-i", base + "/two.mp4")
        assert code == 0, log
        assert len(streams) == 2, (streams.keys(), log)
        assert decrypted(streams[0], "a") and decrypted(streams[1], "b"), log
        assert sorted(kid for kid, _, _ in requests) == sorted([kid_a, kid_t]), requests
        code, streams, log = read("-decryption_keys", f"{kid_a}={key_a}",
                                  "-decryption_key_url", key_url, "-i", base + "/two.mp4")
        assert code == 0 and decrypted(streams[0], "a") and decrypted(streams[1], "b"), log
        assert [kid for kid, _, _ in requests] == [kid_t], requests
        answers[kid_t] = key_b.encode()  # a wrong key only breaks its track
        code, streams, log = read("-decryption_key_url", key_url, "-i", base + "/two.mp4")
        assert decrypted(streams[0], "a") and not decrypted(streams[1], "b"), log
        print("PASS CENC key request, MP4: one request per track KID, decryption_keys first, "
              "the key of a KID only for its track")
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def run(*arguments):
    result = subprocess.run(arguments, capture_output=True, timeout=20)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors="replace"))
    return result.stdout.decode()


def check_segment_query(ffmpeg, root):
    """url_add_query and inherit_manifest_query reach every segment url."""
    template = (root / "static.mpd").read_text()
    assert 'media="chunk-stream' in template, template
    # a manifest whose segment urls carry the token already
    (root / "tokened.mpd").write_text(re.sub(
        r'((?:media|initialization)="[^"?]+)"', r'\1?token=abc"', template))
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            path, _, query = self.path.partition("?")
            requests.append(self.path)
            file = root / path.lstrip("/")
            status = 200
            if not file.is_file():
                status = 404
            elif path.endswith(".m4s"):
                parts = query.split("&") if query else []
                if any(part not in parts for part in self.server.required):
                    status = 403
            payload = file.read_bytes() if status == 200 else b""
            self.send_response(status)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        for manifest, options, required, expected_query, success in (
            ("static.mpd?token=abc", (), ["token=abc"], "", False),
            ("static.mpd?token=abc", ("-inherit_manifest_query", "1"), ["token=abc"],
             "token=abc", True),
            ("static.mpd", ("-url_add_query", "auth=x%2Fy"), ["auth=x%2Fy"],
             "auth=x%2Fy", True),
            ("static.mpd?token=abc", ("-inherit_manifest_query", "1", "-url_add_query", "?auth=1"),
             ["token=abc", "auth=1"], "token=abc&auth=1", True),
            ("tokened.mpd?token=abc", ("-inherit_manifest_query", "1"), ["token=abc"],
             "token=abc", True),
        ):
            requests.clear()
            server.required = required
            result = subprocess.run(
                [ffmpeg, "-nostdin", "-hide_banner", "-v", "error", "-f", "dash", *options,
                 "-i", f"{base}/{manifest}", "-map", "0", "-c", "copy", "-f", "null", "-"],
                capture_output=True, timeout=60)
            log = result.stderr.decode(errors="replace")[-4000:]
            segments = [path for path in requests if ".m4s" in path]
            assert segments, (manifest, options, requests, log)
            assert all(path.partition("?")[2] == expected_query for path in segments), (
                manifest, options, segments)
            if success:
                assert result.returncode == 0, (manifest, options, log)
                assert len(segments) >= 10, segments
            print(f"PASS DASH segment query manifest={manifest} options={list(options)}: "
                  f"{len(segments)} segment requests with query '{expected_query}'")
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def check_keys_not_logged(ffmpeg, root):
    """Content keys do not reach the log, not even with -v debug: the DASH
    keys of the options and of the manifest, and the key the mov demuxer
    takes from decryption_keys. The command line itself is echoed at debug
    level, those lines are left out."""
    key, kid = "00112233445566778899aabbccddeeff", "0f0e0d0c0b0a09080706050403020100"
    template = (root / "static.mpd").read_text()
    (root / "keyed.mpd").write_text(
        template.replace("<Representation ", f'<Representation cenc_decryption_key="{key}" ')
                .replace("<Representation ", f'<Representation cenc_decryption_keys="{kid}={key}" ', 1))
    assert "cenc_decryption_keys" in (root / "keyed.mpd").read_text(), template
    run(ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2", "-i", str(root / "input.pcm"),
        "-t", "2", "-c:a", "aac", "-f", "mp4",
        "-movflags", "frag_keyframe+empty_moov+default_base_moof",
        "-encryption_scheme", "cenc-aes-ctr", "-encryption_key", key,
        "-encryption_kid", kid, str(root / "cenc.mp4"))

    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *arguments, **keywords):
            super().__init__(*arguments, directory=str(root), **keywords)

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        for name, source, options in (
            ("DASH option", f"{base}/static.mpd", ("-cenc_decryption_audio_key", key)),
            ("DASH manifest", f"{base}/keyed.mpd", ()),
            ("mov decryption_keys", f"{base}/cenc.mp4", ("-decryption_keys", f"{kid}={key}")),
        ):
            result = subprocess.run(
                [ffmpeg, "-nostdin", "-hide_banner", "-v", "debug", *options,
                 "-i", source, "-map", "0", "-c", "copy", "-f", "null", "-"],
                capture_output=True, timeout=60)
            log = result.stderr.decode(errors="replace")
            assert result.returncode == 0, (name, log[-4000:])
            leaks = [line for line in log.splitlines() if key in line.lower()
                     and "option" not in line.lower() and "argument" not in line.lower()]
            assert not leaks, (name, leaks)
            print(f"PASS content key not logged at debug level: {name}")
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--driver", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ffmpeg-dash-http-") as directory:
        root = Path(directory)
        audio = root / "input.pcm"
        audio.write_bytes(struct.pack("<hh", 4000, -4000) * 48000 * 8)
        run(args.ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2",
            "-i", str(audio), "-map", "0:a", "-map", "0:a", "-c:a", "aac",
            "-b:a:0", "64k", "-b:a:1", "96k", "-seg_duration", "1",
            "-use_template", "1", "-use_timeline", "1", "-adaptation_sets",
            "id=0,streams=0,1", "-f", "dash", str(root / "static.mpd"))
        check_segment_query(args.ffmpeg, root)
        check_keys_not_logged(args.ffmpeg, root)
        run(args.ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2",
            "-i", str(audio), "-t", "3", "-c:a", "aac", "-seg_duration", "1",
            "-single_file", "1", "-f", "dash", str(root / "range.mpd"))
        ns = {"d": "urn:mpeg:dash:schema:mpd:2011"}
        ET.register_namespace("", ns["d"])
        nested = ET.parse(root / "range.mpd").getroot()
        period = nested.find("d:Period", ns)
        period.insert(0, ET.Element(f"{{{ns['d']}}}BaseURL"))
        period[0].text = "nested/period/"
        adaptation = period.find("d:AdaptationSet", ns)
        adaptation.insert(0, ET.Element(f"{{{ns['d']}}}BaseURL"))
        adaptation[0].text = "adaptation/"
        nested_dir = root / "nested" / "period" / "adaptation"
        nested_dir.mkdir(parents=True)
        for rep in adaptation.findall("d:Representation", ns):
            name = rep.find("d:BaseURL", ns).text
            (nested_dir / name).write_bytes((root / name).read_bytes())
        (root / "nested.mpd").write_bytes(ET.tostring(nested))
        vp9_dir = root / "vp9"
        vp9_dir.mkdir()
        frame = bytes.fromhex("924983425001f801fb0a03c0000800") + bytes(80)
        ivf = b"DKIF" + struct.pack("<HH4sHHIIII", 0, 32, b"VP90", 64, 64, 25, 1, 100, 0)
        ivf += b"".join(struct.pack("<IQ", len(frame), i) + frame for i in range(100))
        (vp9_dir / "input.ivf").write_bytes(ivf)
        run(args.ffmpeg, "-y", "-i", str(vp9_dir / "input.ivf"), "-f", "s16le",
            "-ar", "48000", "-ac", "2", "-i", str(audio), "-map", "0:v", "-map", "1:a",
            "-c:v", "copy", "-c:a", "opus", "-strict", "-2", "-t", "4",
            "-color_trc", "smpte2084", "-color_primaries", "bt2020", "-colorspace", "bt2020nc",
            "-adaptation_sets", "id=0,streams=v id=1,streams=a",
            "-seg_duration", "1", "-dash_segment_type", "webm", "-f", "dash",
            str(vp9_dir / "hint.mpd"))
        for init in vp9_dir.glob("init*"):
            data = init.read_bytes()
            at = data.find(b"\x23\xe3\x83")
            if at >= 0:
                assert data[at + 3] & 0x80
                length = 4 + (data[at + 3] & 0x7f)
                data = (data[:at] + bytes([0xec, 0x80 | (length - 2)]) +
                        bytes(length - 2) + data[at + length:])
            init.write_bytes(data)
        vp9_mpd = ET.parse(vp9_dir / "hint.mpd").getroot()
        for node in vp9_mpd.iter():
            node.attrib.pop("frameRate", None)
        representation = vp9_mpd.find(".//d:Representation", ns)
        representation.set("frameRate", "25")
        (vp9_dir / "hint.mpd").write_bytes(ET.tostring(vp9_mpd))
        representation.attrib.pop("frameRate")
        (vp9_dir / "no-hint.mpd").write_bytes(ET.tostring(vp9_mpd))
        vp9_mpd.find(".//d:AdaptationSet", ns).set("frameRate", "25")
        (vp9_dir / "adaptation-hint.mpd").write_bytes(ET.tostring(vp9_mpd))
        video = root / "video.raw"
        video.write_bytes(bytes([96]) * (16 * 16 * 3 // 2 * 25))
        raw_video = ("-f", "rawvideo", "-pixel_format", "yuv420p",
                     "-video_size", "16x16", "-i", str(video))
        run(args.ffmpeg, "-y", "-stream_loop", "-1", "-f", "s16le",
            "-ar", "48000", "-ac", "2", "-i", str(audio),
            "-stream_loop", "-1", *raw_video, "-map", "1:v",
            "-map", "0:a", "-map", "0:a", "-t", "40", "-c:a", "aac",
            "-c:v", "mpeg2video", "-g", "12", "-bf", "2",
            "-seg_duration", "1", "-single_file", "1", "-f", "dash",
            str(root / "single.mpd"))
        period_seek = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                 profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                 mediaPresentationDuration="PT16S", minBufferTime="PT1S")
        for number, (start, duration) in enumerate(((0, 4), (4, 12))):
            name = f"seek-single-period-{number}.mp4"
            run(args.ffmpeg, "-y", "-stream_loop", "-1", "-f", "s16le",
                "-ar", "48000", "-ac", "2", "-i", str(audio), "-t", str(duration),
                # larger than the network I/O buffer (256 KB), which would hide a
                # file that is opened without seeking
                "-c:a", "aac", "-b:a", "320k", str(root / name))
            period = ET.SubElement(period_seek, f"{{{ns['d']}}}Period",
                                   start=f"PT{start}S", duration=f"PT{duration}S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="audio", lang="en")
            rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                id=f"audio-{number}", mimeType="audio/mp4", bandwidth="128000")
            ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = name
            name = f"seek-single-period-video-{number}.mp4"
            run(args.ffmpeg, "-y", "-stream_loop", "-1", *raw_video, "-t", str(duration),
                "-c:v", "mpeg4", "-bf", "0", "-g", "25", str(root / name))
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="video")
            rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                id=f"video-{number}", mimeType="video/mp4", bandwidth="128000")
            ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = name
        (root / "seek-single-period.mpd").write_bytes(ET.tostring(period_seek))
        run(args.ffmpeg, "-y", "-f", "lavfi", "-i", "testsrc2=size=16x16:rate=25",
            "-t", "12", "-c:v", "mpeg4", "-bf", "0", "-g", "25",
            str(root / "seek-pto-reference-video.mp4"))
        for kind in ("audio", "video"):
            source = root / (f"seek-single-period-1.mp4" if kind == "audio"
                             else "seek-pto-reference-video.mp4")
            run(args.ffmpeg, "-y", "-i", str(source), "-c", "copy",
                "-output_ts_offset", "5", str(root / f"seek-pto-{kind}.mp4"))
        reference = ET.fromstring(ET.tostring(period_seek))
        reference.findall("d:Period", ns)[1].find(
            "d:AdaptationSet[@contentType='video']/d:Representation/d:BaseURL", ns
        ).text = "seek-pto-reference-video.mp4"
        (root / "seek-pto-reference.mpd").write_bytes(ET.tostring(reference))
        levels = ("period", "adaptation", "representation", "default-timescale",
                  "override", "list", "list-adaptation", "list-period")
        for level in levels:
            pto = ET.fromstring(ET.tostring(period_seek))
            period = pto.findall("d:Period", ns)[1]
            for adaptation in period.findall("d:AdaptationSet", ns):
                rep = adaptation.find("d:Representation", ns)
                media = f"seek-pto-{adaptation.get('contentType')}.mp4"
                if level.startswith("list"):
                    rep.remove(rep.find("d:BaseURL", ns))
                    segments = ET.SubElement(rep, f"{{{ns['d']}}}SegmentList")
                    if level == "list":
                        segments.set("timescale", "1000")
                        segments.set("presentationTimeOffset", "5000")
                    elif level == "list-adaptation":
                        adaptation.insert(0, ET.Element(f"{{{ns['d']}}}SegmentList",
                                                       timescale="1000", presentationTimeOffset="5000"))
                    ET.SubElement(segments, f"{{{ns['d']}}}SegmentURL", media=media)
                else:
                    rep.find("d:BaseURL", ns).text = media
                if level in ("adaptation", "representation"):
                    parent = adaptation if level == "adaptation" else rep
                    parent.insert(0, ET.Element(f"{{{ns['d']}}}SegmentBase",
                                                timescale="1000", presentationTimeOffset="5000"))
                elif level == "default-timescale":
                    ET.SubElement(rep, f"{{{ns['d']}}}SegmentBase", presentationTimeOffset="5")
                elif level == "override":
                    adaptation.insert(0, ET.Element(f"{{{ns['d']}}}SegmentBase",
                                                    presentationTimeOffset="7000"))
                    ET.SubElement(rep, f"{{{ns['d']}}}SegmentBase",
                                  presentationTimeOffset="5000")
            if level in ("period", "override"):
                period.insert(0, ET.Element(f"{{{ns['d']}}}SegmentBase", timescale="1000",
                                            presentationTimeOffset="9000" if level == "override" else "5000"))
            elif level == "list-period":
                period.insert(0, ET.Element(f"{{{ns['d']}}}SegmentList",
                                            timescale="1000", presentationTimeOffset="5000"))
            (root / f"seek-pto-{level}.mpd").write_bytes(ET.tostring(pto))
        fallback = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                              profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                              mediaPresentationDuration="PT16S", minBufferTime="PT1S")
        for number, (start, duration) in enumerate(((0, 4), (4, 12))):
            directory = root / f"seek-init-period-{number}"
            directory.mkdir()
            run(args.ffmpeg, "-y", "-i", str(root / f"seek-single-period-{number}.mp4"),
                "-c", "copy", "-use_template", "0", "-use_timeline", "0",
                "-seg_duration", "30", "-f", "dash", str(directory / "manifest.mpd"))
            period = ET.parse(directory / "manifest.mpd").getroot().find("d:Period", ns)
            period.set("start", f"PT{start}S")
            period.set("duration", f"PT{duration}S")
            segments = period.findall(".//d:SegmentURL", ns)
            assert len(segments) == 1
            for node in period.iter():
                for attribute in ("sourceURL", "media"):
                    value = node.get(attribute)
                    if value:
                        node.set(attribute, f"{directory.name}/{value}")
            fallback.append(period)
        (root / "seek-init-period.mpd").write_bytes(ET.tostring(fallback))
        run(args.ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2",
            "-i", str(audio), *raw_video, "-map", "0:a", "-map", "1:v",
            "-t", "1", "-c:a", "aac", "-c:v", "mpeg2video",
            "-streamid", "0:256", "-streamid", "1:257", "-f", "mpegts", str(root / "av.ts"))
        run(args.ffmpeg, "-y", *raw_video, "-c:v", "mpeg2video",
            "-streamid", "0:257", "-f", "mpegts", str(root / "ad.ts"))
        (root / "transition.m3u8").write_text(
            "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:1,\nav.ts\n"
            "#EXT-X-DISCONTINUITY\n#EXTINF:1,\nad.ts\n"
            "#EXT-X-DISCONTINUITY\n#EXTINF:1,\nav.ts\n#EXT-X-ENDLIST\n",
            encoding="ascii")
        config_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                mediaPresentationDuration="PT4S", minBufferTime="PT1S")
        for index, (codec, channels) in enumerate(
                (("aac", 2), ("ac3", 2), ("eac3", 2), ("aac", 1))):
            name = f"config-{index}.mp4"
            run(args.ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2",
                "-i", str(audio), "-t", "1", "-ac", str(channels), "-c:a", codec,
                str(root / name))
            period = ET.SubElement(config_mpd, f"{{{ns['d']}}}Period",
                                   start=f"PT{index}S", duration="PT1S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="audio", lang="en")
            ET.SubElement(adaptation, f"{{{ns['d']}}}Role",
                          schemeIdUri="urn:mpeg:dash:role:2011", value="main")
            rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                id=f"audio-{index}", mimeType="audio/mp4", bandwidth="128000")
            ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = name
        (root / "config.mpd").write_bytes(ET.tostring(config_mpd))
        for source, name in ((0, "live-mixed-aac.mp4"),
                             (1, "live-mixed-ac3.mp4"),
                             (2, "live-mixed-cs.mp4")):
            (root / name).write_bytes((root / f"config-{source}.mp4").read_bytes())
        mixed_initial = ET.fromstring(ET.tostring(config_mpd))
        for period in mixed_initial.findall("d:Period", ns)[1:]:
            mixed_initial.remove(period)
        mixed_initial.set("type", "dynamic")
        mixed_initial.set("startover", "1")
        mixed_initial.set("timeShiftBufferDepth", "PT100S")
        mixed_initial.set("minimumUpdatePeriod", "PT1000S")
        mixed_initial.set("availabilityStartTime", time.strftime(
            "%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - 5)))
        mixed_initial.attrib.pop("mediaPresentationDuration", None)
        mixed_initial.find("d:Period", ns).set("duration", "PT60S")
        rep = mixed_initial.find(".//d:Representation", ns)
        rep.set("codecs", "mp4a.40.2")
        rep.find("d:BaseURL", ns).text = "live-mixed-aac.mp4"
        mixed_changed = ET.fromstring(ET.tostring(mixed_initial))
        future = ET.fromstring(ET.tostring(config_mpd.findall("d:Period", ns)[1]))
        future.set("start", "PT60S")
        rep = future.find(".//d:Representation", ns)
        rep.set("codecs", "ac-3")
        rep.find("d:BaseURL", ns).text = "live-mixed-ac3.mp4"
        adaptation = ET.SubElement(future, f"{{{ns['d']}}}AdaptationSet",
                                   contentType="audio", lang="cs", audioSamplingRate="48000")
        rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                            id="future-cs", mimeType="audio/mp4", codecs="ec-3",
                            bandwidth="128000")
        ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = "live-mixed-cs.mp4"
        mixed_changed.append(future)
        mixed_versions = [ET.tostring(mixed_initial), ET.tostring(mixed_changed)]
        nested_config = ET.fromstring(ET.tostring(config_mpd))
        for index, period in enumerate(nested_config.findall("d:Period", ns)):
            period.insert(0, ET.Element(f"{{{ns['d']}}}BaseURL"))
            period[0].text = f"config-period-{index}/"
            directory = root / period[0].text
            directory.mkdir()
            name = f"config-{index}.mp4"
            (directory / name).write_bytes((root / name).read_bytes())
        (root / "nested-config.mpd").write_bytes(ET.tostring(nested_config))
        codec_catalog = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                   profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                   mediaPresentationDuration="PT3S", minBufferTime="PT1S")
        for index, entries in enumerate((
                (("aac", 0, "mp4a.40.2", 64000), ("ac3", 1, "ac-3", 128000)),
                (("ac3", 1, "ac-3", 64000), ("aac", 0, "mp4a.40.2", 192000)),
                (("eac3-low", 2, "ec-3", 64000), ("eac3-high", 2, "ec-3", 192000)))):
            period = ET.SubElement(codec_catalog, f"{{{ns['d']}}}Period",
                                   start=f"PT{index}S", duration="PT1S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="audio", lang="en")
            for name, media, codec, bandwidth in entries:
                rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                    id=name, mimeType="audio/mp4", codecs=codec,
                                    bandwidth=str(bandwidth))
                ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = f"config-{media}.mp4"
        (root / "codec-catalog.mpd").write_bytes(ET.tostring(codec_catalog))
        run(args.ffmpeg, "-y", *raw_video, "-c:v", "mpeg2video", "-g", "1",
            str(root / "config-video.mp4"))
        missing_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                 profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                 mediaPresentationDuration="PT3S", minBufferTime="PT1S")
        for index in range(3):
            period = ET.SubElement(missing_mpd, f"{{{ns['d']}}}Period",
                                   start=f"PT{index}S", duration="PT1S")
            for kind, filename in (("video", "config-video.mp4"), ("audio", "config-0.mp4")):
                if kind == "audio" and index == 1:
                    continue
                attrs = {"contentType": kind}
                if kind == "audio":
                    attrs["lang"] = "en"
                adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet", attrs)
                rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                    id=kind, mimeType=f"{kind}/mp4", bandwidth="128000")
                ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = filename
        (root / "seek-gap.mpd").write_bytes(ET.tostring(missing_mpd))
        catalog_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                 profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                                 mediaPresentationDuration="PT5S", minBufferTime="PT1S")
        for name in ("en", "cs-low", "cs-high", "sk", "pt"):
            (root / f"catalog-{name}.mp4").write_bytes((root / "config-0.mp4").read_bytes())
        catalogs = (("en",), ("cs-low", "cs-high", "sk", "en"),
                    ("cs-low", "cs-high", "sk", "en"), ("pt",),
                    ("cs-low", "cs-high", "sk", "en"))
        for index, tracks in enumerate(catalogs):
            period = ET.SubElement(catalog_mpd, f"{{{ns['d']}}}Period",
                                   start=f"PT{index}S", duration="PT1S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet", contentType="video")
            rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                id="video", mimeType="video/mp4", bandwidth="128000")
            ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = "config-video.mp4"
            for name in tracks:
                lang = name.split("-")[0]
                adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                           contentType="audio", lang=lang, audioSamplingRate="48000")
                ET.SubElement(adaptation, f"{{{ns['d']}}}Role",
                              schemeIdUri="urn:mpeg:dash:role:2011", value="main")
                rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                    id="cs-high" if name == "cs-high" else "shared",
                                    mimeType="audio/mp4", codecs="mp4a.40.2",
                                    bandwidth="192000" if name == "cs-high" else "128000")
                ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = f"catalog-{name}.mp4"
        (root / "catalog.mpd").write_bytes(ET.tostring(catalog_mpd))
        empty_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                               profiles="urn:mpeg:dash:profile:isoff-on-demand:2011",
                               mediaPresentationDuration="PT3S", minBufferTime="PT1S")
        for index, lang in enumerate(("en", "pt", "en")):
            period = ET.SubElement(empty_mpd, f"{{{ns['d']}}}Period",
                                   start=f"PT{index}S", duration="PT1S")
            adaptation = ET.SubElement(period, f"{{{ns['d']}}}AdaptationSet",
                                       contentType="audio", lang=lang, audioSamplingRate="48000")
            rep = ET.SubElement(adaptation, f"{{{ns['d']}}}Representation",
                                id="audio", mimeType="audio/mp4", codecs="mp4a.40.2",
                                bandwidth="128000")
            ET.SubElement(rep, f"{{{ns['d']}}}BaseURL").text = f"catalog-{lang}.mp4"
        (root / "catalog-empty.mpd").write_bytes(ET.tostring(empty_mpd))
        return_mpd = ET.Element(f"{{{ns['d']}}}MPD", type="static",
                                profiles="urn:mpeg:dash:profile:isoff-live:2011",
                                mediaPresentationDuration="PT3S", minBufferTime="PT0.1S")
        for index, lang in enumerate(("en", "cs", "en")):
            directory = root / f"return-{index}"
            directory.mkdir()
            run(args.ffmpeg, "-y", *raw_video, "-f", "s16le", "-ar", "48000", "-ac", "2",
                "-i", str(audio), "-map", "0:v", "-map", "1:a", "-metadata:s:a:0", f"language={lang}",
                "-t", "1", "-c:v", "mpeg2video", "-g", "12", "-bf", "0",
                "-c:a", "aac" if index == 0 else "eac3",
                "-adaptation_sets", "id=0,streams=v id=1,streams=a", "-seg_duration", "0.48",
                "-use_template", "1", "-use_timeline", "1", "-f", "dash", str(directory / "manifest.mpd"))
            period = ET.parse(directory / "manifest.mpd").getroot().find("d:Period", ns)
            period.set("start", f"PT{index}S")
            period.set("duration", "PT1S")
            for node in period.iter():
                for attribute in ("media", "initialization", "sourceURL"):
                    value = node.get(attribute)
                    if value:
                        node.set(attribute, f"return-{index}/{value}")
            return_mpd.append(period)
        (root / "catalog-return.mpd").write_bytes(ET.tostring(return_mpd))
        same_mpd = ET.fromstring(ET.tostring(return_mpd))
        for adaptation in same_mpd.findall(".//d:AdaptationSet[@contentType='audio']", ns):
            adaptation.set("lang", "en")
        (root / "catalog-same.mpd").write_bytes(ET.tostring(same_mpd))
        live0 = ET.fromstring(ET.tostring(catalog_mpd))
        live_periods = live0.findall("d:Period", ns)
        for period in live_periods[1:]:
            live0.remove(period)
        live0.set("type", "dynamic")
        live0.set("startover", "1")
        live0.set("timeShiftBufferDepth", "PT100S")
        live0.set("minimumUpdatePeriod", "PT0S")
        live0.set("availabilityStartTime", time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - 10)))
        live1 = ET.fromstring(ET.tostring(live0))
        live1.find("d:Period", ns).append(ET.fromstring(ET.tostring(
            catalog_mpd.findall("d:Period", ns)[1].findall("d:AdaptationSet", ns)[1])))
        live3 = ET.fromstring(ET.tostring(live1))
        future = ET.fromstring(ET.tostring(catalog_mpd.findall("d:Period", ns)[3]))
        future.set("start", "PT1S")
        live3.append(future)
        live4 = ET.fromstring(ET.tostring(live3))
        first = live4.find("d:Period", ns)
        first.remove(next(a for a in first.findall("d:AdaptationSet", ns) if a.get("lang") == "cs"))
        live5 = ET.fromstring(ET.tostring(live4))
        live5.remove(live5.find("d:Period", ns))
        live6 = ET.fromstring(ET.tostring(live5))
        live6.set("type", "static")
        live6.set("mediaPresentationDuration", "PT2S")
        live_catalogs = [ET.tostring(m) for m in (live0, live1, live1, live3, live4, live5, live6)]
        ad_versions = []
        for ad, programme in (({"start": "PT0S", "duration": "PT8S"}, "PT8S"),
                              ({"start": "PT0S"}, "PT0S"), ({"start": "PT0S"}, "PT8S")):
            ad_mpd = ET.parse(root / "static.mpd").getroot()
            for name in ("startover", "timeShiftBufferDepth", "minimumUpdatePeriod"):
                ad_mpd.set(name, live0.get(name))
            ad_mpd.set("type", "dynamic")
            ad_mpd.set("availabilityStartTime",
                       time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - 60)))
            ad_mpd.attrib.pop("mediaPresentationDuration", None)
            first = ad_mpd.find("d:Period", ns)
            second = ET.fromstring(ET.tostring(first))
            for name in ("start", "duration"):
                first.attrib.pop(name, None)
                second.attrib.pop(name, None)
            first.attrib.update(ad, id="ad")
            second.attrib.update(start=programme, id="programme")
            ad_mpd.append(second)
            ad_versions.append(ET.tostring(ad_mpd))
        single = ET.parse(root / "single.mpd").getroot()
        for representation in single.findall(".//d:Representation", ns):
            segments = representation.find("d:SegmentList", ns)
            initialization = segments.find("d:Initialization", ns)
            segment_base = ET.Element(f"{{{ns['d']}}}SegmentBase")
            segment_base.append(initialization)
            representation.remove(segments)
            representation.append(segment_base)
        (root / "single.mpd").write_bytes(ET.tostring(single))
        mpd = ET.parse(root / "static.mpd").getroot()
        mpd.set("type", "dynamic")
        mpd.set("minimumUpdatePeriod", "PT0S")
        mpd.set("suggestedPresentationDelay", "PT3S")
        mpd.attrib.pop("mediaPresentationDuration", None)
        initial_mpd = ET.fromstring(ET.tostring(mpd))
        for timeline in initial_mpd.findall(".//d:SegmentTimeline", ns):
            assert len(timeline) == 2, ET.tostring(initial_mpd)
            timeline[1].set("r", "1")
        initial = ET.tostring(initial_mpd)
        for template in mpd.findall(".//d:SegmentTemplate", ns):
            timeline = template.find("d:SegmentTimeline", ns)
            first = timeline[0]
            start = int(first.get("t", "0"))
            duration = int(first.get("d"))
            repeat = int(first.get("r", "0"))
            if repeat:
                first.set("t", str(start + duration))
                first.set("r", str(repeat - 1))
            else:
                timeline.remove(first)
                timeline[0].set("t", str(start + duration))
            template.set("startNumber", str(int(template.get("startNumber", "1")) + 1))
        rotated = ET.tostring(mpd)
        attempts = Counter()
        requests = []
        slow_representation = False
        flaky_fragment = None

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_GET(self):
                nonlocal flaky_fragment
                attempts[self.path] += 1
                requests.append((self.path, self.headers.get("Range")))
                status, payload = 200, b"fragment"
                if self.path.startswith("/late"):
                    status = 404 if attempts[self.path] < 3 else 200
                elif self.path.startswith("/missing"):
                    status = 404
                elif self.path.startswith("/forbidden"):
                    status = 403
                elif self.path == "/manifest.mpd":
                    payload = initial if attempts[self.path] == 1 else rotated
                elif self.path == "/catalog-live.mpd":
                    payload = live_catalogs[min(attempts[self.path] - 1, len(live_catalogs) - 1)]
                elif self.path == "/ad-break.mpd":
                    payload = ad_versions[min(attempts[self.path] - 1, len(ad_versions) - 1)]
                elif self.path == "/mixed-codec-live.mpd":
                    payload = mixed_versions[min(attempts[self.path] - 1, 1)]
                else:
                    if slow_representation and self.path == "/init-stream1.m4s":
                        time.sleep(1.1)
                    file = root / self.path.lstrip("/")
                    if file.exists():
                        payload = file.read_bytes()
                    else:
                        status = 404
                    if slow_representation and self.path.startswith("/chunk-stream0-"):
                        if flaky_fragment is None:
                            flaky_fragment = self.path
                        if self.path == flaky_fragment and attempts[self.path] < 3:
                            status = 404
                range_header = self.headers.get("Range")
                total = len(payload)
                if status == 200 and range_header:
                    match = re.fullmatch(r"bytes=(\d+)-(\d*)", range_header)
                    assert match, range_header
                    start = int(match[1])
                    end = min(int(match[2]) if match[2] else total - 1, total - 1)
                    payload = payload[start:end + 1]
                    status = 206
                self.send_response(status)
                if status == 206:
                    self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                try:
                    self.wfile.write(payload)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def handle(self):
                try:
                    super().handle()
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def log_message(self, *_):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        base = f"http://127.0.0.1:{server.server_port}"
        try:
            output = run(args.driver, "mixed-codec-refresh", base + "/mixed-codec-live.mpd")
            assert "result=0" in output and attempts["/mixed-codec-live.mpd"] >= 4, output
            assert attempts["/live-mixed-ac3.mp4"] and not attempts["/live-mixed-cs.mp4"], requests
            print("PASS DASH mixed-codec live refresh: no early catalog, correct transition, stable repeat")
            output = run(args.driver, "ad-break", base + "/ad-break.mpd")
            assert "result=0" in output and "last=8." in output, output
            print("PASS DASH live advert break: audio without a gap, reloads with other Period lengths")
            output = run(args.driver, "catalog-refresh", base + "/catalog-live.mpd")
            assert "result=0" in output, output
            assert not attempts["/catalog-cs-low.mp4"] and not attempts["/catalog-pt.mp4"], requests
            print("PASS DASH live catalog: refresh, future announcement, expiry, seek and completion")
            output = run(args.driver, "catalog", base + "/catalog.mpd")
            assert len(re.findall(r"catalog=\d+ generation=\d+ streams=\d+", output)) == 5, output
            assert not attempts["/catalog-cs-low.mp4"] and not attempts["/catalog-sk.mp4"], requests
            print("PASS DASH catalog: new, missing and returning languages and distinct bitrates")
            output = run(args.driver, "catalog-seek", base + "/catalog.mpd")
            assert "result=0" in output, output
            print("PASS DASH catalog: forward/backward seeks retain logical stream indices")
            output = run(args.driver, "single-file-period-seek", base + "/seek-single-period.mpd")
            assert "result=0" in output, output
            print("PASS DASH single-file periods: forward/backward seeks reach target timestamps")
            reference = run(args.driver, "single-file-period-seek", base + "/seek-pto-reference.mpd")
            reference_checksums = re.findall(r"target=(\d+) type=1 first=\d+ checksum=(\d+)", reference)
            assert len(reference_checksums) == 3, reference
            reference_frames = {}
            for kind in ("v", "a"):
                frames = run(args.ffmpeg, "-i", base + "/seek-pto-reference.mpd",
                             "-map", f"0:{kind}", "-c", "copy", "-f", "framecrc", "-")
                reference_frames[kind] = [line.split(",")[:6] for line in frames.splitlines()
                                          if line and not line.startswith("#")]
            for level in levels:
                output = run(args.driver, "single-file-period-seek",
                             base + f"/seek-pto-{level}.mpd")
                assert "result=0" in output, output
                assert re.findall(r"target=(\d+) type=1 first=\d+ checksum=(\d+)", output) == \
                    reference_checksums, output
                for kind in ("v", "a"):
                    frames = run(args.ffmpeg, "-i", base + f"/seek-pto-{level}.mpd",
                                 "-map", f"0:{kind}", "-c", "copy", "-f", "framecrc", "-")
                    actual = [line.split(",")[:6] for line in frames.splitlines()
                              if line and not line.startswith("#")]
                    expected = reference_frames[kind]
                    assert actual == expected, (level, kind, len(actual), len(expected),
                                                next(((a, b) for a, b in zip(actual, expected) if a != b), None))
            print("PASS DASH single-file periods: inherited presentation-time offsets")
            output = run(args.driver, "single-file-period-fallback", base + "/seek-init-period.mpd")
            assert "result=0" in output, output
            print("PASS DASH periods with separate initialization: seeks restart at fragment boundary")
            output = run(args.driver, "catalog-empty", base + "/catalog-empty.mpd")
            assert "result=0" in output, output
            print("PASS DASH audio-only catalog: EAGAIN exposes fallback without early media fetch")
            output = run(args.driver, "catalog-return", base + "/catalog-return.mpd")
            assert "result=0" in output, output
            print("PASS DASH returning audio track: no stale parser-buffered frame")
            output = run(args.driver, "catalog-same", base + "/catalog-same.mpd")
            assert "result=0" in output, output
            print("PASS DASH reused audio track: no repeated fragment timestamps")
            output = run(args.driver, "seek-missing", base + "/seek-gap.mpd")
            assert "result=0" in output, output
            print("PASS DASH seek: missing language is not substituted, later seek restores it")
            output = run(args.driver, "probe-config", base + "/config.mpd")
            assert "result=0" in output, output
            output = run(args.driver, "probe-seek", base + "/config.mpd")
            assert "result=0" in output, output
            print("PASS DASH probing: buffered packets precede period configuration update")
            output = run(args.driver, "config", base + "/config.mpd")
            configs = re.findall(r"codec=(\w+) generation=(\d+) rate=(\d+) channels=(\d+) "
                                 r"period=(\d+) id=([\w-]+) role=(\w+) default=(\d+)", output)
            changes = [item for i, item in enumerate(configs) if not i or item != configs[i - 1]]
            assert changes == [("aac", "0", "48000", "2", "0", "audio-0", "main", "1"),
                               ("ac3", "1", "48000", "2", "1000", "audio-1", "main", "1"),
                               ("eac3", "2", "48000", "2", "2000", "audio-2", "main", "1"),
                               ("aac", "3", "48000", "1", "3000", "audio-3", "main", "1")], changes
            print("PASS DASH codec configurations: AAC -> AC-3 -> E-AC-3 -> mono AAC")
            output = run(args.driver, "config", base + "/nested-config.mpd")
            assert "period=3000" in output, output
            assert all(attempts[f"/config-period-{i}/config-{i}.mp4"] for i in range(4)), requests
            print("PASS DASH multi-period relative BaseURLs")
            output = run(args.driver, "codec-catalog", base + "/codec-catalog.mpd")
            assert "result=0" in output, output
            print("PASS DASH codec preference, bitrate-order reversal and forced codec changes")
            for manifest in ("hint.mpd", "adaptation-hint.mpd", "no-hint.mpd"):
                output = run(args.driver, "frame-rate", base + "/vp9/" + manifest)
                assert "result=0" in output, output
            print("PASS DASH WebM frame-rate probing with and without MPD hint")
            output = run(args.driver, "switch", base + "/single.mpd")
            starts = re.findall(r"stage=(\d+) type=(\d+) first_us=(-?\d+)", output)
            assert len(starts) == 10, output
            targets = (0, 12375000, 4375000, 30375000, 32375000)
            for stage, kind, pts in starts:
                # MPEG-2 GOP is 12 frames at 25 fps; AAC may need one
                # preroll frame before the frame containing the seek point.
                tolerance = 480000 if int(kind) == 0 else 43000
                assert abs(int(pts) - targets[int(stage)]) <= tolerance, output
            print("PASS single-file DASH: startup, fractional closed-track seeks and direct reactivation")
            for path, live, cancel, expected, success in (
                ("/late.m4s", 1, 0, 3, True),
                ("/missing.m4s", 1, 0, 3, False),
                ("/forbidden.m4s", 1, 0, 1, False),
                ("/missing-vod.m4s", 0, 0, 1, False),
                ("/missing-cancel.m4s", 1, 40, 1, False),
            ):
                output = run(args.driver, "fragment", base + path, str(live), str(cancel))
                match = re.search(r"result=(-?\d+) elapsed=(\d+)", output)
                result, elapsed = map(int, match.groups())
                assert (result >= 0) == success, output
                assert attempts[path] == expected, (path, attempts, output)
                if cancel:
                    assert elapsed < 250000, output
                elif expected == 3:
                    assert 800000 <= elapsed < 3000000, output
            print("PASS actual HTTP retries: late/exhausted/forbidden/VOD/cancel and delay bounds")
            slow_representation = True
            output = run(args.driver, "manifest", base + "/manifest.mpd")
            packets = re.findall(r"packet=(\d+) type=(\d+) pts=(-?\d+)", output)
            first_pts = {}
            for stream, kind, pts in packets:
                first_pts.setdefault(stream, int(pts))
            assert len(first_pts) == 2, output
            assert max(first_pts.values()) - min(first_pts.values()) < 1024, first_pts
            assert attempts["/manifest.mpd"] >= 2, requests
            assert flaky_fragment and attempts[flaky_fragment] == 3, requests
            assert any(re.search(r"chunk-stream[01]-0000[4-8]", path) for path, _ in requests), requests
            assert all(header is None for path, header in requests if path.endswith(".m4s")), requests
            print("PASS startup manifest rotation: both representations progress with shared media origin")
            print("PASS standalone DASH segments: no unnecessary HTTP Range requests")
            output = run(args.driver, "manifest", base + "/range.mpd")
            assert "packet=" in output, output
            ranges = [header for path, header in requests if path.endswith("-stream0.mp4")]
            assert len(ranges) >= 3 and all(ranges), requests
            assert len(set(ranges)) >= 3, ranges
            print("PASS single-file DASH: distinct initialization and media byte ranges")
            output = run(args.driver, "manifest", base + "/nested.mpd")
            assert "packet=" in output, output
            nested_ranges = [header for path, header in requests
                             if path == "/nested/period/adaptation/range-stream0.mp4"]
            assert len(nested_ranges) >= 3 and all(nested_ranges), requests
            assert len(set(nested_ranges)) >= 3, nested_ranges
            print("PASS DASH nested Period/AdaptationSet/Representation BaseURLs with byte ranges")
            output = run(args.driver, "manifest", base + "/transition.m3u8")
            packets = re.findall(r"packet=(\d+) type=(\d+) pts=(-?\d+)", output)
            audio_streams = {stream for stream, kind, _ in packets if kind == "1"}
            video_streams = {stream for stream, kind, _ in packets if kind == "0"}
            assert len(audio_streams) == len(video_streams) == 1, output
            assert audio_streams.isdisjoint(video_streams), output
            assert attempts["/ad.ts"] and attempts["/av.ts"] >= 2, requests
            assert output.count(f"packet={next(iter(audio_streams))} type=1") > 60, output
            print("PASS HLS A/V -> video-only ad -> A/V: distinct stable slots and returning audio")
        finally:
            server.shutdown()
            server.server_close()
            thread.join()
        check_cenc_key_request(args.ffmpeg, root)


if __name__ == "__main__":
    main()
