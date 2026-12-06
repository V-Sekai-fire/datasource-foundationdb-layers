#!/usr/bin/env python3
"""Post netphysd's metrics record file to an OTLP collector as http/protobuf (/v1/metrics).

  post_metrics_file.py <record-file> <collector-url>   post every record, then delete what was posted
  post_metrics_file.py <record-file> --dry [body-out]  encode only; the record file is left as it is

Each record (4-byte little-endian length, one ScopeMetrics) goes in one ResourceMetrics whose resource
comes from OTEL_RESOURCE_ATTRIBUTES (key=value,...; values percent-encoded) at post time, so a credential
the collector wants as a resource attribute stays out of netphysd, its image and its file.
"""
import os
import sys
import urllib.parse
import urllib.request


def varint(value):
    out = bytearray()
    while value >= 0x80:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def field(number, payload):
    return varint((number << 3) | 2) + varint(len(payload)) + payload


def records(data):
    found, at = [], 0
    while at < len(data):
        if len(data) - at < 4:
            sys.exit("RESULT: FAIL the record file is cut short")
        length = int.from_bytes(data[at : at + 4], "little")
        if len(data) - at - 4 < length:
            sys.exit("RESULT: FAIL the record file is cut short")
        found.append(data[at + 4 : at + 4 + length])
        at += 4 + length
    return found


def resource():
    attributes = b""
    for pair in filter(None, os.environ.get("OTEL_RESOURCE_ATTRIBUTES", "").split(",")):
        key, _, value = pair.partition("=")
        key, value = urllib.parse.unquote(key.strip()), urllib.parse.unquote(value.strip())
        attributes += field(1, field(1, key.encode()) + field(2, field(1, value.encode())))
    return attributes


def request(scope_records):
    # ExportMetricsServiceRequest.resource_metrics 1; ResourceMetrics resource 1, scope_metrics 2.
    resource_metrics = field(1, resource()) + b"".join(field(2, r) for r in scope_records)
    return field(1, resource_metrics)


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    path, target = argv[1], argv[2]
    if target == "--dry":
        with open(path, "rb") as file:
            found = records(file.read())
        body = request(found)
        if len(argv) > 3:
            with open(argv[3], "wb") as out:
                out.write(body)
        print(f"RESULT: PASS dry {len(found)} records {len(body)} bytes")
        return
    # netphysd appends whole records; renaming first means it starts a fresh file and nothing is lost.
    posting = path + ".posting"
    if os.path.exists(path):
        taking = path + ".taking"
        os.replace(path, taking)
        with open(taking, "rb") as source, open(posting, "ab") as pending:
            pending.write(source.read())
        os.remove(taking)
    if not os.path.exists(posting):
        print("RESULT: PASS 0 records")
        return
    with open(posting, "rb") as file:
        found = records(file.read())
    if not found:
        os.remove(posting)
        print("RESULT: PASS 0 records")
        return
    post = urllib.request.Request(
        target.rstrip("/") + "/v1/metrics",
        data=request(found),
        headers={"Content-Type": "application/x-protobuf"},
        method="POST",
    )
    with urllib.request.urlopen(post, timeout=30) as response:
        status = response.status
    if not 200 <= status < 300:
        sys.exit(f"RESULT: FAIL {status}")
    os.remove(posting)
    print(f"RESULT: PASS {status} {len(found)} records")


if __name__ == "__main__":
    main(sys.argv)
