#!/usr/bin/env python3
"""Publish Phase 1 carrier-format version 2 pairs and verify them with SPV."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

from pqc_v2_roundtrip import build, field, outputs, run, set_transcript, tx, txid


def p2pkh_address_from_script(script):
    if not re.fullmatch(r"76a914[0-9a-f]{40}88ac", script, re.IGNORECASE):
        raise ValueError("sender WIF, address and P2PKH script do not match")
    payload = b"\x1e" + bytes.fromhex(script[6:46])
    checksum = hashlib.sha256(hashlib.sha256(payload).digest()).digest()[:4]
    number = int.from_bytes(payload + checksum, "big")
    alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"
    address = ""
    while number:
        number, remainder = divmod(number, 58)
        address = alphabet[remainder] + address
    return address


def save(path, data):
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    with os.fdopen(fd, "w") as file:
        file.write(data)


def rest(port, path):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=10) as response:
            return response.read().decode()
    except (urllib.error.URLError, TimeoutError):
        return ""


def wait_for(predicate, scanner, timeout, description):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if scanner.poll() is not None:
            raise RuntimeError("SPV scanner exited before " + description)
        if predicate():
            return
        time.sleep(3)
    raise RuntimeError("timed out waiting for " + description)


def broadcast(sendtx, raw, expected, directory, name):
    result = subprocess.run([sendtx, "-s", "45", raw], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    save(directory / (name + "-relay.log"), result.stdout)
    requested = re.search(r"^Requested from nodes: (\d+)$", result.stdout, re.MULTILINE)
    seen = re.search(r"^Seen on other nodes: (\d+)$", result.stdout, re.MULTILINE)
    observed = False
    observation_error = ""
    if not result.returncode and expected in result.stdout and requested and int(requested.group(1)) > 0:
        if seen and int(seen.group(1)) > 0:
            observed = True
        else:
            for _ in range(10):
                for url in ("https://api.blockcypher.com/v1/doge/main/txs/" + expected,
                            "https://sochain.com/api/v3/transaction/DOGE/" + expected):
                    try:
                        with urllib.request.urlopen(url, timeout=10) as response:
                            data = json.load(response)
                            observed = data.get("hash") == expected or data.get("data", {}).get("hash") == expected
                    except (urllib.error.URLError, TimeoutError) as exc:
                        observation_error = str(exc)
                    if observed:
                        break
                if observed:
                    break
                time.sleep(3)
    if not observed:
        raise RuntimeError(name + " relay was not confirmed; inspect saved artifacts before retrying" +
                           (": " + observation_error if observation_error else ""))
    print(name, "relayed:", expected, flush=True)


def main():
    with tempfile.TemporaryDirectory(prefix="pqc-v2-wif-") as directory:
        main_with_wif_directory(Path(directory))


def main_with_wif_directory(wif_directory):
    parser = argparse.ArgumentParser(description=__doc__)
    def funding_option(*names):
        return next((os.environ[name] for name in names if os.environ.get(name)), None)

    txid_default = funding_option("FUNDED_UTXO_TXID", "CHAINED_UTXO_TXID", "START_TXID")
    vout_default = funding_option("FUNDED_UTXO_VOUT", "CHAINED_UTXO_VOUT", "START_VOUT")
    value_default = funding_option("FUNDED_UTXO_VALUE_KOINU", "CHAINED_UTXO_VALUE_KOINU", "START_VALUE_KOINU")
    script_default = funding_option("FUNDED_UTXO_SCRIPT_PUBKEY", "CHAINED_UTXO_SCRIPT_PUBKEY", "START_SCRIPT_PUBKEY")
    parser.add_argument("--algorithm", choices=("all", "falcon", "mldsa44", "raccoong"), default="all")
    parser.add_argument("--such", default="./such")
    parser.add_argument("--spvnode", default="./spvnode")
    parser.add_argument("--sendtx", default="./sendtx")
    parser.add_argument("--address", default=os.environ.get("FUNDED_ADDR"), required=not os.environ.get("FUNDED_ADDR"))
    parser.add_argument("--wif-file", required=not os.environ.get("FUNDED_WIF"))
    parser.add_argument("--txid", default=txid_default, required=not txid_default)
    parser.add_argument("--vout", type=int, default=vout_default, required=vout_default is None)
    parser.add_argument("--value", type=int, default=value_default, required=value_default is None)
    parser.add_argument("--script", default=script_default, required=not script_default)
    parser.add_argument("--output-dir", default=str(Path(tempfile.gettempdir()) / f"pqc-mainnet-{os.getpid()}"),
                        help="new directory for recovery artifacts and evidence")
    parser.add_argument("--timeout", type=int, default=os.environ.get("SPV_TIMEOUT_SECONDS", 3600))
    parser.add_argument("--commit-fee", type=int, default=os.environ.get("TX_FEE_KOINU", 20000000))
    parser.add_argument("--carrier-value", type=int, default=os.environ.get("CARRIER_VALUE_KOINU", 25000000))
    parser.add_argument("--reveal-fee", type=int, default=os.environ.get("TX_R_FEE_KOINU"))
    parser.add_argument("--reveal-fee-per-part", type=int, default=20000000)
    parser.add_argument("--prepare-fee", type=int, default=5000000)
    parser.add_argument("--prepared-tx", help="reuse a preparation transaction from an earlier run")
    parser.add_argument("--resume-falcon", help="resume after publishing the Falcon pair using its saved JSON")
    parser.add_argument("--resume-dir", help="resume already-published stages from an earlier artifact directory")
    parser.add_argument("--broadcast", action="store_true", default=os.environ.get("AUTO_BROADCAST") == "1",
                        help="authorize real mainnet transactions")
    args = parser.parse_args()
    if not args.broadcast:
        parser.error("--broadcast is required; this program spends mainnet funds")
    if os.environ.get("NETWORK", "mainnet") != "mainnet":
        parser.error("this runner supports mainnet only")
    if os.environ.get("CARRIER_ENABLED", "1") != "1" or os.environ.get("SPV_REQUIRE_VALIDATION", "1") != "1":
        parser.error("Phase 1 end-to-end testing requires a carrier and SPV verification")
    for unsupported in ("RAW_UNSIGNED_TX", "SPV_HEADERS_FILE", "SPV_WALLET_FILE"):
        if os.environ.get(unsupported):
            parser.error(unsupported + " is not supported by this runner")
    if args.resume_falcon and args.resume_dir:
        parser.error("choose either --resume-falcon or --resume-dir")
    if (args.resume_falcon or args.resume_dir) and (not args.prepared_tx or args.algorithm != "all"):
        parser.error("resuming stages requires --prepared-tx and the full cascade")
    if min(args.value, args.timeout, args.commit_fee, args.carrier_value,
           args.reveal_fee_per_part, args.prepare_fee) <= 0 or args.vout < 0:
        parser.error("values must be positive and vout nonnegative")
    directory = Path(args.output_dir).absolute()
    directory.mkdir(mode=0o700)
    evidence_path = directory / "evidence.log"
    save(evidence_path, "Phase 1 carrier format version 2 (not Phase 2 consensus)\n"
         "Mainnet run started " + time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()) + "\n")
    tool_log = directory / "such.log"
    save(tool_log, "")
    set_transcript(tool_log)

    def record(line):
        with evidence_path.open("a") as file:
            file.write(line + "\n")

    if not args.wif_file:
        wif_path = wif_directory / "wif"
        save(wif_path, os.environ["FUNDED_WIF"].strip() + "\n")
        args.wif_file = str(wif_path)
    os.environ.pop("FUNDED_WIF", None)
    pubout = run(args.such, "generate_public_key", "--wif-file", args.wif_file)
    pubkey = bytes.fromhex(field(pubout, "public key hex"))
    address_match = re.search(r"^p2pkh address: (\S+)$", pubout, re.MULTILINE)
    if (len(pubkey) != 33 or not address_match or address_match.group(1) != args.address
            or p2pkh_address_from_script(args.script) != args.address):
        raise ValueError("sender WIF, address and P2PKH script do not match")
    if args.prepared_tx:
        prepared = bytes.fromhex(Path(args.prepared_tx).read_text().strip())
        if txid(prepared) != args.txid or args.vout != 0 or outputs(prepared) != [(args.value, bytes.fromhex(args.script))]:
            raise ValueError("prepared transaction does not match the funding output")
        with urllib.request.urlopen("https://api.blockcypher.com/v1/doge/main/txs/" + args.txid,
                                    timeout=15) as response:
            observed = json.load(response)
        if observed.get("hash") != args.txid or observed.get("double_spend") is not False:
            raise ValueError("prepared transaction was not observed on the network")
    else:
        with urllib.request.urlopen("https://api.blockcypher.com/v1/doge/main/addrs/" +
                                    args.address + "?unspentOnly=true", timeout=15) as response:
            funding = json.load(response)
        matches = [item for item in funding.get("txrefs", [])
                   if item.get("tx_hash") == args.txid and item.get("tx_output_n") == args.vout
                   and item.get("value") == args.value and item.get("spent") is False
                   and item.get("confirmations", 0) > 0]
        if len(matches) != 1:
            raise ValueError("confirmed unspent funding output and value were not verified")
    algorithms = ("falcon", "mldsa44", "raccoong") if args.algorithm == "all" else (args.algorithm,)
    preview = argparse.Namespace(**vars(args))
    preview.txid, preview.vout = "00" * 32, 0
    preview.value = args.value if args.prepared_tx else args.value - args.prepare_fee
    for algorithm in algorithms:
        preview.algorithm = algorithm
        result = build(preview)
        preview.txid, preview.vout, preview.value = result["txc_txid"], 1, result["txc_change"]
        print("Offline preflight passed:", algorithm, "parts", result["parts"], flush=True)
        record(f"{algorithm} synthetic preflight=passed")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    logpath = directory / "spvnode.log"
    spvlog = open(logpath, "x", buffering=1)
    scanner = subprocess.Popen(
        ["stdbuf", "-oL", "-eL", args.spvnode, "-l", "-c", "-d", "-p", "-b",
         "-a", args.address, "-w", str(directory / "wallet.db"),
         "-h", str(directory / "headers.db"), "-u", f"127.0.0.1:{port}", "scan"],
        stdout=spvlog, stderr=subprocess.STDOUT)
    try:
        wait_for(lambda: bool(rest(port, "/getChaintip")), scanner, args.timeout, "SPV REST readiness")
        # A fresh wallet needs the funding parent; create it after the checkpoint.
        script = bytes.fromhex(args.script)
        if args.prepared_tx:
            signed, prep_id = prepared, args.txid
        else:
            if args.value <= args.prepare_fee:
                raise ValueError("insufficient funding")
            preparation = tx([(args.txid, args.vout)], [(args.value - args.prepare_fee, script)])
            signed = bytes.fromhex(field(run(args.such, "sign", "-x", preparation.hex(), "-s", args.script,
                                             "-i", 0, "-h", 1, "--wif-file", args.wif_file), "signed TX"))
            if outputs(signed) != [(args.value - args.prepare_fee, script)] or signed[41] == 0:
                raise RuntimeError("preparatory transaction was not signed as expected")
            prep_id = txid(signed)
            save(directory / "prepare.hex", signed.hex() + "\n")
            broadcast(args.sendtx, signed.hex(), prep_id, directory, "prepare")
        wait_for(lambda: rest(port, "/getRawTx?txid=" + prep_id).strip() == signed.hex(),
                 scanner, args.timeout, "confirmed preparatory transaction in SPV wallet")
        record(f"preparation txid={prep_id} wallet_parent=observed " +
               ("source=existing" if args.prepared_tx else f"fee={args.prepare_fee}"))
        args.txid, args.vout = prep_id, 0
        if not args.prepared_tx:
            args.value -= args.prepare_fee

        def verify_reveal(algorithm, result):
            marker = f"[{algorithm}-v2] Reveal signature and carrier verification PASSED "
            matched = []
            def found():
                for line in logpath.read_text(errors="replace").splitlines():
                    if (marker in line and f"txc={result['txc_txid']}" in line
                            and f"txr={result['txr_txid']}" in line
                            and f"commit={result['commitment']}" in line):
                        matched.append(line)
                        return True
                return False
            wait_for(found, scanner, args.timeout, algorithm + " exact v2 SPV verification")
            record(matched[0])
            record(f"{algorithm} parts={result['parts']} restore_index={result['restore_index']} "
                   f"txc_bytes={result['txc_bytes']} txr_bytes={result['txr_bytes']} "
                   f"commit_fee={result['commit_fee']} reveal_fee={result['reveal_fee']} "
                   "tampered_signature=rejected" +
                   (" legacy_context=rejected" if algorithm == "mldsa44" else ""))
            print(matched[0], flush=True)

        remaining = algorithms
        resumed = []
        if args.resume_falcon:
            resumed = [("falcon", Path(args.resume_falcon))]
        elif args.resume_dir:
            previous = Path(args.resume_dir)
            for name in algorithms:
                path = previous / (name + ".json")
                if not path.exists():
                    break
                resumed.append((name, path))
            if not resumed:
                raise ValueError("resume directory contains no saved Falcon stage")
        for name, path in resumed:
            result = json.loads(path.read_text())
            txc_raw = bytes.fromhex(result["txc"])
            if (result["algorithm"] != name or txid(txc_raw) != result["txc_txid"]
                    or txid(bytes.fromhex(result["txr"])) != result["txr_txid"]
                    or txc_raw[4] != 1 or txc_raw[5:37][::-1].hex() != args.txid
                    or int.from_bytes(txc_raw[37:41], "little") != args.vout
                    or outputs(txc_raw)[1] != (result["txc_change"], script)):
                raise ValueError("saved " + name + " transactions do not match the cascade")
            save(directory / (name + ".json"), json.dumps(result, indent=2) + "\n")
            record(f"{name} TX_C previously sent={result['txc_txid']}")
            record(f"{name} TX_R previously sent={result['txr_txid']}")
            verify_reveal(name, result)
            args.txid, args.vout, args.value = result["txc_txid"], 1, result["txc_change"]
            remaining = remaining[1:]
        for algorithm in remaining:
            args.algorithm = algorithm
            result = build(args)
            save(directory / (algorithm + ".json"), json.dumps(result, indent=2) + "\n")
            broadcast(args.sendtx, result["txc"], result["txc_txid"], directory, algorithm + "-txc")
            record(f"{algorithm} TX_C relayed={result['txc_txid']}")
            broadcast(args.sendtx, result["txr"], result["txr_txid"], directory, algorithm + "-txr")
            record(f"{algorithm} TX_R relayed={result['txr_txid']}")
            verify_reveal(algorithm, result)
            args.txid, args.vout, args.value = result["txc_txid"], 1, result["txc_change"]
        record("run=complete")
        print("Evidence saved:", evidence_path, flush=True)
    except (OSError, ValueError, RuntimeError) as exc:
        record("run=incomplete error=" + str(exc))
        raise
    finally:
        scanner.terminate()
        try:
            scanner.wait(timeout=15)
        except subprocess.TimeoutExpired:
            scanner.kill()
            scanner.wait()
        spvlog.close()
        sections = [("Run", evidence_path), ("such output", tool_log)]
        sections.extend((path.stem, path) for path in sorted(directory.glob("*-relay.log")))
        sections.append(("SPV output", logpath))
        combined = "".join(f"=== {title} ===\n{path.read_text()}\n" for title, path in sections)
        save(directory / "mainnet_run.log", combined)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as exc:
        print("error:", exc, file=sys.stderr)
        sys.exit(1)
