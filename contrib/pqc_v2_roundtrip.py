#!/usr/bin/env python3
"""Build a Phase 1 carrier-format version 2 pair, not a Phase 2 consensus proof."""

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

transcript_path = None


def set_transcript(path):
    global transcript_path
    transcript_path = path


def record_tool_output(command, args, result):
    if transcript_path is None:
        return
    output = result.stdout + result.stderr
    output = re.sub(r"(?im)^([ \t]*secret key:[ \t]*).*$", r"\1[REDACTED]", output)
    for index, value in enumerate(args[:-1]):
        if value == "-p" and args[index + 1]:
            output = output.replace(str(args[index + 1]), "[REDACTED]")
    with open(transcript_path, "a") as transcript:
        transcript.write(f"=== such {command} (exit {result.returncode}) ===\n")
        transcript.write(output)
        if output and not output.endswith("\n"):
            transcript.write("\n")


def compact(n):
    if n < 253:
        return bytes([n])
    if n <= 65535:
        return b"\xfd" + struct.pack("<H", n)
    return b"\xfe" + struct.pack("<I", n)


def tx(inputs, outputs):
    data = struct.pack("<I", 1) + compact(len(inputs))
    for txid, index in inputs:
        data += bytes.fromhex(txid)[::-1] + struct.pack("<I", index) + b"\x00\xff\xff\xff\xff"
    data += compact(len(outputs))
    for value, script in outputs:
        data += struct.pack("<Q", value) + compact(len(script)) + script
    return data + b"\x00\x00\x00\x00"


def txid(raw):
    return hashlib.sha256(hashlib.sha256(raw).digest()).digest()[::-1].hex()


def outputs(raw):
    pos = 4

    def read(n):
        nonlocal pos
        if pos + n > len(raw):
            raise ValueError("truncated transaction")
        result = raw[pos:pos+n]
        pos += n
        return result

    def varint():
        prefix = read(1)[0]
        return int.from_bytes(read({253: 2, 254: 4, 255: 8}[prefix]), "little") if prefix >= 253 else prefix

    for _ in range(varint()):
        read(36)
        read(varint())
        read(4)
    result = []
    for _ in range(varint()):
        value = int.from_bytes(read(8), "little")
        result.append((value, read(varint())))
    read(4)
    if pos != len(raw):
        raise ValueError("trailing transaction data")
    return result


def field(text, label):
    matches = re.findall(r"^" + re.escape(label) + r":\s*([0-9a-fA-F]+)\s*$", text, re.MULTILINE)
    if len(matches) != 1:
        raise RuntimeError("missing or ambiguous " + label)
    return matches[0].lower()


def run(such, command, *args):
    process = subprocess.run([such, "-c", command, *map(str, args)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    record_tool_output(command, args, process)
    if process.returncode:
        raise RuntimeError(command + " failed: " + process.stderr.strip())
    return process.stdout


def must_reject(such, command, *args):
    result = subprocess.run([such, "-c", command, *map(str, args)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    record_tool_output(command, args, result)
    if result.returncode != 1 or not any(marker in result.stdout for marker in ("FAILED:", "Error:")):
        raise RuntimeError(command + " did not report the expected rejection")


def build(args):
    script = bytes.fromhex(args.script)
    if len(script) != 25 or not script.startswith(bytes.fromhex("76a914")) or not script.endswith(bytes.fromhex("88ac")):
        raise ValueError("funding script must be P2PKH")
    if len(bytes.fromhex(args.txid)) != 32:
        raise ValueError("funding txid must be 32 bytes")
    if args.value <= args.commit_fee + 1000000:
        raise ValueError("funding value is insufficient")
    wif = getattr(args, "wif", None)
    if wif is None:
        wif = Path(args.wif_file).read_text().strip()
    if not wif or "\n" in wif:
        raise ValueError("invalid WIF file")
    base = tx([(args.txid, args.vout)], [(1000000, script),
                                         (args.value - args.commit_fee - 1000000, script)])
    digest = field(run(args.such, "tx_sighash32", "-x", base.hex(), "-s", args.script, "-i", 0, "-h", 1), "tx_sighash32")
    keygen = {"falcon": "falcon_keygen", "mldsa44": "dilithium2_keygen", "raccoong": "raccoong_keygen"}[args.algorithm]
    keyout = run(args.such, keygen)
    pk, sk = field(keyout, "public key"), field(keyout, "secret key")
    del keyout
    with tempfile.TemporaryDirectory(prefix="pqc-v2-key-") as directory:
        skfile = Path(directory) / "key"
        fd = os.open(skfile, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "w") as key_file:
            key_file.write(sk + "\n")
        del sk
        signature = field(run(args.such, args.algorithm + "_sign", "--sk-file", skfile, "-x", digest), "signature")
        run(args.such, args.algorithm + "_verify", "-k", pk, "-s", signature, "-x", digest)
        bad_signature = ("01" if signature[:2] == "00" else "00") + signature[2:]
        must_reject(args.such, args.algorithm + "_verify", "-k", pk, "-s", bad_signature, "-x", digest)
        if args.algorithm == "mldsa44":
            must_reject(args.such, "dilithium2_verify", "-k", pk, "-s", signature, "-x", digest)

    commitment = hashlib.sha256(bytes.fromhex(pk + signature)).hexdigest()
    tag = {"falcon": "464c4331", "mldsa44": "44494c32", "raccoong": "52434734"}[args.algorithm]
    parts = (len(bytes.fromhex(pk + signature)) + 1334) // 1335
    if args.value - args.commit_fee - 1000000 <= parts * args.carrier_value:
        raise ValueError("funding value cannot cover carrier outputs")
    command = args.algorithm + "_v2_build_commit_tx"
    common = ["-s", args.script, "-k", pk, "-m", signature, "-p", wif, "-i", 1]
    must_reject(args.such, command, "-x", base.hex(), "-s", args.script,
                "-k", pk, "-m", bad_signature, "-p", wif, "-i", 1,
                "--carrier-value", args.carrier_value)
    unsigned = bytes.fromhex(field(run(args.such, command, "-x", base.hex(), *common,
                                       "--carrier-value", args.carrier_value), "TX_C"))
    out = outputs(unsigned)
    if (len(out) != parts + 3 or out[0] != (1000000, script)
            or out[1] != (args.value - args.commit_fee - 1000000 - parts * args.carrier_value, script)
            or out[2] != (0, bytes.fromhex("6a24" + tag + commitment))
            or any(value != args.carrier_value or len(spk) != 23 or spk[:2] != b"\xa9\x14" or spk[-1:] != b"\x87"
                   for value, spk in out[3:])):
        raise RuntimeError("commitment transaction outputs do not match v2 expectations")
    signed = bytes.fromhex(field(run(args.such, "sign", "-x", unsigned.hex(), "-s", args.script,
                                      "-i", 0, "-h", 1, "-p", wif), "signed TX"))
    if outputs(signed) != out:
        raise RuntimeError("signing changed transaction outputs")
    reveal_fee = getattr(args, "reveal_fee", None)
    if reveal_fee is None:
        reveal_fee = parts * args.reveal_fee_per_part
    if reveal_fee <= 0:
        raise ValueError("reveal fee must be positive")
    reveal_value = parts * args.carrier_value - reveal_fee
    if reveal_value <= 100000:
        raise ValueError("carrier value cannot cover reveal fee and output")
    template = tx([(txid(signed), i + 3) for i in range(parts)], [(reveal_value, script)])
    reveal = bytes.fromhex(field(run(args.such, args.algorithm + "_v2_build_reveal_tx",
                                      "-x", signed.hex(), *common, "--txr-template", template.hex()), "TX_R"))
    if outputs(reveal) != [(reveal_value, script)]:
        raise RuntimeError("reveal output differs from template")
    return {
        "algorithm": args.algorithm, "commitment": commitment, "sighash": digest,
        "txc": signed.hex(), "txc_txid": txid(signed), "txr": reveal.hex(), "txr_txid": txid(reveal),
        "parts": parts, "txc_change": out[1][0], "txr_value": reveal_value,
        "commit_fee": args.commit_fee, "reveal_fee": reveal_fee,
        "txc_bytes": len(signed), "txr_bytes": len(reveal), "restore_index": 1,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("algorithm", choices=("falcon", "mldsa44", "raccoong"))
    parser.add_argument("--such", default="./such")
    parser.add_argument("--wif-file", required=True)
    parser.add_argument("--txid", required=True)
    parser.add_argument("--vout", type=int, required=True)
    parser.add_argument("--value", type=int, required=True, help="funding value in koinu")
    parser.add_argument("--script", required=True)
    parser.add_argument("--commit-fee", type=int, default=20000000)
    parser.add_argument("--carrier-value", type=int, default=25000000)
    parser.add_argument("--reveal-fee-per-part", type=int, default=20000000)
    parser.add_argument("--output", required=True, help="new private artifact file (contains signed transactions)")
    args = parser.parse_args()
    if args.vout < 0 or min(args.value, args.commit_fee, args.carrier_value, args.reveal_fee_per_part) <= 0:
        parser.error("values must be positive and vout nonnegative")
    result = build(args)
    fd = os.open(args.output, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    with os.fdopen(fd, "w") as out:
        json.dump(result, out, indent=2)
        out.write("\n")
    print("Local v2 build and reveal verification passed:", args.algorithm,
          "TX_C", result["txc_txid"], "TX_R", result["txr_txid"],
          "commitment", result["commitment"], "parts", result["parts"])


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as exc:
        print("error:", exc, file=sys.stderr)
        sys.exit(1)
