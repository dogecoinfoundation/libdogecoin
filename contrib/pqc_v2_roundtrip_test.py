#!/usr/bin/env python3
"""Offline tests of the mainnet v2 transaction builder."""

import argparse
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import urllib.error
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "contrib"))
from pqc_v2_roundtrip import build, outputs, run, set_transcript
from pqc_v2_mainnet import broadcast, main, rest


class RoundtripTest(unittest.TestCase):
    def test_all_algorithms(self):
        such = os.environ["DOGECOIN_SUCH_PATH"]
        with tempfile.TemporaryDirectory() as directory:
            wif = Path(directory) / "wif"
            wif.write_text("QNvtKnf9Qi7jCRiPNsHhvibNo6P5rSHR1zsg3MvaZVomB2J3VnAG\n")
            args = argparse.Namespace(
                such=such, wif_file=str(wif), txid="11" * 32, vout=0,
                value=1499056000, script="76a9145398e88e10eef2f3a03c4deb24695b6679f8ac2688ac",
                commit_fee=20000000, carrier_value=25000000, reveal_fee_per_part=20000000,
            )
            for name, count in (("falcon", 2), ("mldsa44", 3), ("raccoong", 28)):
                with self.subTest(algorithm=name):
                    args.algorithm = name
                    result = build(args)
                    self.assertEqual(result["parts"], count)
                    self.assertEqual(result["restore_index"], 1)
                    self.assertEqual(len(outputs(bytes.fromhex(result["txc"]))), count + 3)
                    self.assertEqual(outputs(bytes.fromhex(result["txr"]))[0][0], result["txr_value"])
            args.algorithm = "falcon"
            args.reveal_fee = 30000000
            self.assertEqual(build(args)["reveal_fee"], 30000000)

    def test_ambiguous_relay_requires_independent_observation(self):
        txid = "ab" * 32
        output = ("Start broadcasting transaction: " + txid +
                  "\nRequested from nodes: 1\nSeen on other nodes: 0\n")
        result = subprocess.CompletedProcess([], 0, stdout=output)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            with mock.patch("pqc_v2_mainnet.subprocess.run", return_value=result), \
                 mock.patch("pqc_v2_mainnet.urllib.request.urlopen",
                            return_value=io.BytesIO(('{"hash":"' + txid + '"}').encode())):
                broadcast("sendtx", "00", txid, path, "observed")
            with mock.patch("pqc_v2_mainnet.subprocess.run", return_value=result), \
                 mock.patch("pqc_v2_mainnet.urllib.request.urlopen",
                            side_effect=urllib.error.URLError("not found")), \
                 mock.patch("pqc_v2_mainnet.time.sleep"):
                with self.assertRaisesRegex(RuntimeError, "relay was not confirmed"):
                    broadcast("sendtx", "00", txid, path, "missing")

    def test_scanner_timeout_is_retryable(self):
        with mock.patch("pqc_v2_mainnet.urllib.request.urlopen", side_effect=TimeoutError()):
            self.assertEqual(rest(1, "/getChaintip"), "")

    def test_wif_file_validation(self):
        such = os.environ["DOGECOIN_SUCH_PATH"]
        key = "QNvtKnf9Qi7jCRiPNsHhvibNo6P5rSHR1zsg3MvaZVomB2J3VnAG"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "wif"
            for value, valid in ((key + "\n", True), (key + "\nextra", False),
                                 (key + "\0", False), (key + "x", False), ("", False)):
                with self.subTest(valid=valid, length=len(value)):
                    path.write_bytes(value.encode())
                    result = subprocess.run([such, "-c", "generate_public_key", "--wif-file", str(path)],
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode == 0, valid)
                    self.assertNotIn(key, result.stdout + result.stderr)

    def test_tool_transcript_redacts_private_keys(self):
        result = subprocess.CompletedProcess(
            [], 0, stdout="public key:  abcd\nsecret key:  deadbeef\n",
            stderr="sender key: test-wif\n")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "such.log"
            path.touch(mode=0o600)
            set_transcript(path)
            try:
                with mock.patch("pqc_v2_roundtrip.subprocess.run", return_value=result):
                    run("such", "falcon_keygen", "-p", "test-wif")
                output = path.read_text()
                self.assertIn("public key:  abcd", output)
                self.assertIn("secret key:  [REDACTED]", output)
                self.assertNotIn("deadbeef", output)
                self.assertNotIn("test-wif", output)
            finally:
                set_transcript(None)

    def test_original_funding_environment_is_accepted(self):
        variables = {
            "FUNDED_WIF": "test-key", "FUNDED_ADDR": "DCm7oSg95sxwn3sWxYUDHgKKbB2mDmuR3B",
            "START_TXID": "11" * 32, "START_VOUT": "0", "START_VALUE_KOINU": "1499056000",
            "START_SCRIPT_PUBKEY": "76a9145398e88e10eef2f3a03c4deb24695b6679f8ac2688ac",
            "AUTO_BROADCAST": "1",
        }
        public = ("public key hex: 039803a4972e7e158b90d8b5b1aab58cc633074c14af3586ccb49f9133cdc585aa\n"
                  "p2pkh address: DCm7oSg95sxwn3sWxYUDHgKKbB2mDmuR3B\n")
        with tempfile.TemporaryDirectory() as directory:
            argv = ["mainnet", "--output-dir", str(Path(directory) / "run")]
            try:
                with mock.patch.dict(os.environ, variables, clear=True), \
                     mock.patch.object(sys, "argv", argv), \
                     mock.patch("pqc_v2_mainnet.run", return_value=public), \
                     mock.patch("hashlib.new", side_effect=ValueError("unsupported hash type ripemd160")), \
                     mock.patch("pqc_v2_mainnet.urllib.request.urlopen",
                                side_effect=urllib.error.URLError("offline")):
                    with self.assertRaisesRegex(urllib.error.URLError, "offline"):
                        main()
            finally:
                set_transcript(None)

    def test_sender_funding_mismatches_are_rejected(self):
        variables = {
            "FUNDED_WIF": "test-key", "FUNDED_ADDR": "DCm7oSg95sxwn3sWxYUDHgKKbB2mDmuR3B",
            "START_TXID": "11" * 32, "START_VOUT": "0", "START_VALUE_KOINU": "1499056000",
            "START_SCRIPT_PUBKEY": "76a9145398e88e10eef2f3a03c4deb24695b6679f8ac2688ac",
            "AUTO_BROADCAST": "1",
        }
        public = ("public key hex: 039803a4972e7e158b90d8b5b1aab58cc633074c14af3586ccb49f9133cdc585aa\n"
                  "p2pkh address: DCm7oSg95sxwn3sWxYUDHgKKbB2mDmuR3B\n")
        for name, value in (("START_SCRIPT_PUBKEY", "76a914" + "00" * 20 + "88ac"),
                            ("START_SCRIPT_PUBKEY", "76a914" + "00" * 20 + "88ad"),
                            ("FUNDED_ADDR", "DCm7oSg95sxwn3sWxYUDHgKKbB2mDmuR3C")):
            with self.subTest(name=name, value=value), tempfile.TemporaryDirectory() as directory:
                env = dict(variables, **{name: value})
                argv = ["mainnet", "--output-dir", str(Path(directory) / "run")]
                try:
                    with mock.patch.dict(os.environ, env, clear=True), \
                         mock.patch.object(sys, "argv", argv), \
                         mock.patch("pqc_v2_mainnet.run", return_value=public), \
                         mock.patch("pqc_v2_mainnet.urllib.request.urlopen") as network:
                        with self.assertRaisesRegex(ValueError, "sender WIF, address and P2PKH script do not match"):
                            main()
                        network.assert_not_called()
                finally:
                    set_transcript(None)


if __name__ == "__main__":
    unittest.main()
