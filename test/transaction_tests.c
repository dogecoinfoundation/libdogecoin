/**********************************************************************
 * Copyright (c) 2022 bluezr                                          *
 * Copyright (c) 2022-2023 The Dogecoin Foundation                     *
 * Distributed under the MIT software license, see the accompanying    *
 * file COPYING or http://www.opensource.org/licenses/mit-license.php. *
 **********************************************************************/

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <test/utest.h>

#include <dogecoin/address.h>
#include <dogecoin/buffer.h>
#include <dogecoin/chainparams.h>
#include <dogecoin/ecc.h>
#include <dogecoin/key.h>
#include <dogecoin/koinu.h>
#include <dogecoin/transaction.h>
#include <dogecoin/tx.h>
#include <dogecoin/utils.h>
#include <dogecoin/wallet.h>
#include <dogecoin/pqc_dilithium.h>
#include <dogecoin/pqc_falcon.h>
#include <dogecoin/pqc_carrier.h>
#ifdef USE_LIBOQS
#include <oqs/sig.h>
#endif
#ifdef USE_RACCOON_G
#include <dogecoin/pqc_raccoon.h>
#endif
#if !defined(_WIN32)
#include <pthread.h>
#endif

#if defined(USE_LIBOQS) || defined(USE_RACCOON_G)
static cstring* test_pqc_v2_noncanonical_scriptsig(const dogecoin_pqc_carrier_v2_part* part)
{
    uint8_t hdr[8] = {2, part->part_index, part->part_total, part->restore_index,
                      part->pk_len >> 8, part->pk_len,
                      part->full_len >> 8, part->full_len};
    cstring* redeem = NULL;
    if (!dogecoin_pqc_carrier_v2_redeem(part, &redeem)) return NULL;
    cstring* ss = cstr_new_sz(256);
    if (!ss) {
        cstr_free(redeem, true);
        return NULL;
    }
    cstr_append_c(ss, 8);
    cstr_append_buf(ss, part->tag, 8);
    cstr_append_c(ss, 8);
    cstr_append_buf(ss, hdr, 8);
    for (size_t i = 0; i < 3; ++i) {
        cstr_append_c(ss, (char)part->chunk_len[i]);
        if (part->chunk_len[i])
            cstr_append_buf(ss, part->chunks[i], part->chunk_len[i]);
    }
    cstr_append_c(ss, (char)part->signature_len);
    cstr_append_buf(ss, part->signature, part->signature_len);
    cstr_append_c(ss, OP_PUSHDATA1);
    cstr_append_c(ss, (char)redeem->len);
    cstr_append_buf(ss, redeem->str, redeem->len);
    cstr_free(redeem, true);
    return ss;
}

static void test_pqc_v2_canonical_chunks(void)
{
    uint8_t data[] = {0x42, 0x43, 0x44};
    uint8_t signature[73] = {0x30};
    signature[72] = SIGHASH_ALL;
    dogecoin_pqc_carrier_v2_part part = {0}, parsed;
    memcpy(part.tag, "DIL2FULL", 8);
    part.part_total = 1;
    part.pk_len = 1;
    part.full_len = 2;
    part.sender_pubkey[0] = 2;
    part.chunks[0] = data;
    part.chunk_len[0] = 2;
    part.signature = signature;
    part.signature_len = sizeof(signature);
    cstring* valid = NULL;
    u_assert_true(dogecoin_pqc_carrier_v2_scriptsig(&part, &valid));
    u_assert_true(dogecoin_pqc_carrier_v2_parse(valid, &parsed));
    cstr_free(valid, true);

    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        part.part_total = scenario == 2 ? 2 : 1;
        part.chunk_len[0] = scenario == 0 ? 3 : scenario == 1 ? 1 : 2;
        part.chunks[1] = data + 1;
        part.chunk_len[1] = scenario == 1 ? 1 : 0;
        cstring* rejected = NULL;
        u_assert_true(!dogecoin_pqc_carrier_v2_scriptsig(&part, &rejected));
        cstring* ss = test_pqc_v2_noncanonical_scriptsig(&part);
        u_assert_true(ss != NULL);
        u_assert_true(!dogecoin_pqc_carrier_v2_parse(ss, &parsed));
        dogecoin_tx* txr = dogecoin_tx_new();
        dogecoin_tx_in* in = dogecoin_tx_in_new();
        in->script_sig = ss;
        u_assert_true(vector_add(txr->vin, in));
        uint8_t tag[4], commitment[32], *pk = NULL, *sig = NULL;
        size_t pk_len = 0, sig_len = 0;
        u_assert_true(!dogecoin_pqc_carrier_v2_extract(
            txr, tag, &pk, &pk_len, &sig, &sig_len, commitment));
        dogecoin_tx_free(txr);
    }
}
#endif

#ifdef USE_LIBOQS
static void test_pqc_v2_reveal(void)
{
    dogecoin_key key;
    dogecoin_pubkey pub;
    dogecoin_privkey_init(&key);
    u_assert_true(dogecoin_privkey_gen(&key));
    dogecoin_pubkey_init(&pub);
    dogecoin_pubkey_from_key(&key, &pub);
    dogecoin_tx *txc = dogecoin_tx_new(), *txr = dogecoin_tx_new();
    dogecoin_tx_in* input = dogecoin_tx_in_new();
    input->script_sig = cstr_new_sz(0);
    u_assert_true(vector_add(txc->vin, input));
    u_assert_true(dogecoin_tx_add_p2pkh_out(txc, 1000000000, &pub));
    u_assert_true(dogecoin_tx_add_p2pkh_out(txc, 2000000000, &pub));
    dogecoin_tx_out* prevout = vector_idx(txc->vout, 0);
    uint8_t expected_hash[32], commit[32];
    u_assert_true(dogecoin_tx_sighash32(txc, prevout->script_pubkey, 0, SIGHASH_ALL, expected_hash));
    uint8_t *pk = NULL, *sk = NULL, *pq_sig = NULL;
    size_t pk_len = 0, sk_len = 0, pq_sig_len = 0;
    u_assert_true(dogecoin_dilithium2_keypair(&pk, &pk_len, &sk, &sk_len));
    {
        uint8_t *legacy_sig = NULL;
        size_t legacy_sig_len = 0;
        dogecoin_tx* legacy = dogecoin_tx_new();
        dogecoin_tx_copy(legacy, txc);
        u_assert_true(dogecoin_dilithium2_sign(sk, sk_len, expected_hash, 32,
                                               &legacy_sig, &legacy_sig_len));
        dogecoin_tx* rejected = NULL;
        u_assert_true(!dogecoin_pqc_carrier_v2_build_commit_tx(
            txc, prevout->script_pubkey, (const uint8_t*)"DIL2", 1, 100000000,
            &pub, pk, pk_len, legacy_sig, legacy_sig_len, &rejected));
        u_assert_true(rejected == NULL);
        u_assert_true(dogecoin_dilithium2_commit_bytes(pk, pk_len, legacy_sig,
                                                        legacy_sig_len, commit));
        u_assert_true(dogecoin_tx_add_dilithium2_commit(legacy, commit));
        u_assert_int_eq(dogecoin_tx_sign_input(legacy, prevout->script_pubkey, &key, 0,
                                              SIGHASH_ALL, NULL, NULL, NULL), DOGECOIN_SIGN_OK);
        cstring* raw = cstr_new_sz(1024);
        dogecoin_tx_serialize(raw, legacy);
        uint8_t legacy_hash[32];
        u_assert_true(dogecoin_pqc_carrier_verify_reveal(
            DOGECOIN_PQC_ALGO_DILITHIUM, (const uint8_t*)raw->str, raw->len,
            pk, pk_len, legacy_sig, legacy_sig_len, legacy_hash));
        u_assert_true(memcmp(legacy_hash, expected_hash, sizeof(legacy_hash)) == 0);
        cstr_free(raw, true);
        dogecoin_tx_free(legacy);
        dogecoin_free(legacy_sig);
    }
    u_assert_true(dogecoin_mldsa44_phase1_sign(sk, sk_len, expected_hash, 32, &pq_sig, &pq_sig_len));
    u_assert_true(dogecoin_dilithium2_commit_bytes(pk, pk_len, pq_sig, pq_sig_len, commit));
    size_t full_len = pk_len + pq_sig_len;
    uint8_t* full = dogecoin_malloc(full_len);
    memcpy(full, pk, pk_len);
    memcpy(full + pk_len, pq_sig, pq_sig_len);
    size_t part_count = (full_len + 1334) / 1335;
    u_assert_true(part_count == 3);
    dogecoin_pqc_carrier_v2_part parts[3] = {{0}};
    cstring* redeems[3] = {NULL};
    u_assert_true(dogecoin_tx_add_dilithium2_commit(txc, commit));
    dogecoin_tx_out* restore = vector_idx(txc->vout, 1);
    restore->value -= part_count * 100000000;
    size_t pos = 0;
    for (size_t i = 0; i < part_count; ++i) {
        memcpy(parts[i].tag, "DIL2FULL", 8);
        parts[i].part_index = i;
        parts[i].part_total = part_count;
        parts[i].restore_index = 1;
        parts[i].pk_len = pk_len;
        parts[i].full_len = full_len;
        memcpy(parts[i].sender_pubkey, pub.pubkey, 33);
        for (size_t j = 0; j < 3; ++j) {
            size_t n = full_len - pos;
            if (n > 445) n = 445;
            parts[i].chunks[j] = full + pos;
            parts[i].chunk_len[j] = n;
            pos += n;
        }
        cstring* spk = NULL;
        u_assert_true(dogecoin_pqc_carrier_v2_redeem(&parts[i], &redeems[i]));
        u_assert_true(dogecoin_pqc_carrier_build_p2sh_scriptpubkey(redeems[i], &spk));
        u_assert_true(dogecoin_tx_add_pqc_carrier_outputs(txc, spk, 100000000, 1));
        cstr_free(spk, true);
    }
    u_assert_int_eq(dogecoin_tx_sign_input(txc, prevout->script_pubkey, &key, 0,
                                          SIGHASH_ALL, NULL, NULL, NULL), DOGECOIN_SIGN_OK);
    uint256_t txid;
    dogecoin_tx_hash(txc, txid);
    for (size_t i = 0; i < part_count; ++i) {
        dogecoin_tx_in* in = dogecoin_tx_in_new();
        in->script_sig = cstr_new_sz(0);
        memcpy(in->prevout.hash, txid, sizeof(txid));
        in->prevout.n = 3 + i;
        u_assert_true(vector_add(txr->vin, in));
    }
    u_assert_true(dogecoin_tx_add_p2pkh_out(txr, 200000000, &pub));
    for (size_t i = 0; i < part_count; ++i) {
        uint8_t sighash[32], signature[73];
        size_t siglen = 72;
        u_assert_true(dogecoin_tx_sighash32(txr, redeems[i], i, SIGHASH_ALL, sighash));
        u_assert_true(dogecoin_key_sign_hash(&key, sighash, signature, &siglen));
        signature[siglen++] = SIGHASH_ALL;
        parts[i].signature = signature;
        parts[i].signature_len = siglen;
        dogecoin_tx_in* in = vector_idx(txr->vin, i);
        cstr_free(in->script_sig, true);
        u_assert_true(dogecoin_pqc_carrier_v2_scriptsig(&parts[i], &in->script_sig));
    }
    uint8_t actual_hash[32];
    u_assert_true(dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 100, 2, actual_hash));
    u_assert_true(memcmp(actual_hash, expected_hash, 32) == 0);
    u_assert_true(dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 244, 0, actual_hash));
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 245, 0, actual_hash));
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 100, 1, actual_hash));
    cstring* wrong_prevout = cstr_new_cstr(prevout->script_pubkey);
    wrong_prevout->str[3] ^= 1;
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, wrong_prevout, 100, 1, 100, 2, actual_hash));
    cstr_free(wrong_prevout, true);
    dogecoin_tx_in* in = vector_idx(txr->vin, 1);
    dogecoin_pqc_carrier_v2_part parsed;
    u_assert_true(dogecoin_pqc_carrier_v2_parse(in->script_sig, &parsed));
    size_t sig_offset = (size_t)(parsed.signature - (const uint8_t*)in->script_sig->str);
    in->script_sig->str[sig_offset + 10] ^= 1;
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 100, 2, actual_hash));
    in->script_sig->str[sig_offset + 10] ^= 1;
    in->script_sig->str[21] ^= 1;
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 100, 2, actual_hash));
    in->script_sig->str[21] ^= 1;
    in->prevout.n = 3;
    u_assert_true(!dogecoin_pqc_carrier_v2_verify(txc, txr, prevout->script_pubkey, 100, 1, 100, 2, actual_hash));
    dogecoin_mem_zero(sk, sk_len);
    dogecoin_free(sk);
    dogecoin_free(pk);
    dogecoin_free(pq_sig);
    dogecoin_free(full);
    for (size_t i = 0; i < part_count; ++i) cstr_free(redeems[i], true);
    dogecoin_tx_free(txc);
    dogecoin_tx_free(txr);
    dogecoin_privkey_cleanse(&key);
}
#endif

#ifdef USE_RACCOON_G
static char* test_tx_to_hex(const dogecoin_tx* tx)
{
    cstring* serialized = cstr_new_sz(1024);
    if (!serialized) return NULL;
    dogecoin_tx_serialize(serialized, tx);
    char* hex = dogecoin_malloc(serialized->len * 2 + 1);
    if (hex) utils_bin_to_hex((const uint8_t*)serialized->str,
                              serialized->len, hex);
    cstr_free(serialized, true);
    return hex;
}

#if !defined(_WIN32)
static cstring* test_run_such(const char* command)
{
    FILE* pipe = popen(command, "r");
    if (!pipe) return NULL;
    cstring* output = cstr_new_sz(1024);
    if (!output) {
        pclose(pipe);
        return NULL;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe))
        cstr_append_buf(output, buffer, strlen(buffer));
    int status = pclose(pipe);
    if (status != 0) {
        fprintf(stderr, "such test command failed (%d): %s\n", status, output->str);
        cstr_free(output, true);
        return NULL;
    }
    return output;
}

static char* test_cli_tx_hex(const cstring* output, const char* label)
{
    const char* start = strstr(output->str, label);
    if (!start) return NULL;
    start += strlen(label);
    const char* end = strchr(start, '\n');
    size_t len = end ? (size_t)(end - start) : strlen(start);
    while (len && start[len - 1] == '\r') --len;
    if (!len || (len & 1u)) return NULL;
    char* tx_hex = dogecoin_malloc(len + 1);
    if (!tx_hex) return NULL;
    memcpy(tx_hex, start, len);
    tx_hex[len] = '\0';
    return tx_hex;
}

static dogecoin_bool test_pqc_v2_cli_roundtrip(
    const dogecoin_tx* tx_base, const cstring* prev_script,
    const dogecoin_key* sender_key, const uint8_t* pq_pk, size_t pq_pk_len,
    const uint8_t* pq_sig, size_t pq_sig_len)
{
    const char* such_path = getenv("DOGECOIN_SUCH_PATH");
    if (!such_path) return false;

    dogecoin_pubkey sender_pub;
    dogecoin_pubkey_init(&sender_pub);
    dogecoin_pubkey_from_key(sender_key, &sender_pub);
    char sender_wif[PRIVKEYWIFLEN];
    size_t sender_wif_len = sizeof(sender_wif);
    dogecoin_privkey_encode_wif(sender_key, &dogecoin_chainparams_main,
                                sender_wif, &sender_wif_len);
    char wif_file[] = "/tmp/libdogecoin-wif-XXXXXX";
    int wif_fd = mkstemp(wif_file);
    if (wif_fd < 0) {
        dogecoin_mem_zero(sender_wif, sizeof(sender_wif));
        return false;
    }
    if (fchmod(wif_fd, S_IRUSR | S_IWUSR) != 0) {
        close(wif_fd);
        unlink(wif_file);
        dogecoin_mem_zero(sender_wif, sizeof(sender_wif));
        return false;
    }
    FILE* wif_stream = fdopen(wif_fd, "w");
    if (!wif_stream) {
        close(wif_fd);
        unlink(wif_file);
        dogecoin_mem_zero(sender_wif, sizeof(sender_wif));
        return false;
    }
    dogecoin_bool wif_written = fprintf(wif_stream, "%s\n", sender_wif) >= 0;
    if (fclose(wif_stream) != 0) wif_written = false;
    if (!wif_written) {
        unlink(wif_file);
        dogecoin_mem_zero(sender_wif, sizeof(sender_wif));
        return false;
    }

    char* base_hex = test_tx_to_hex(tx_base);
    char* script_hex = dogecoin_malloc(prev_script->len * 2 + 1);
    char* pk_hex = dogecoin_malloc(pq_pk_len * 2 + 1);
    char* sig_hex = dogecoin_malloc(pq_sig_len * 2 + 1);
    size_t command_len = strlen(such_path) + (base_hex ? strlen(base_hex) : 0) +
                         prev_script->len * 2 + pq_pk_len * 2 + pq_sig_len * 2 + 512;
    char* command = dogecoin_malloc(command_len);
    cstring* cli_output = NULL;
    char* txc_hex = NULL;
    char* txr_hex = NULL;
    dogecoin_tx* txc = NULL;
    dogecoin_tx* txr_template = NULL;
    dogecoin_tx* txr = NULL;
    uint8_t* txc_raw = NULL;
    size_t txc_raw_len = 0, consumed = 0;
    dogecoin_bool ok = false;

    if (!base_hex || !script_hex || !pk_hex || !sig_hex || !command)
        goto cleanup;
    utils_bin_to_hex((const uint8_t*)prev_script->str, prev_script->len, script_hex);
    utils_bin_to_hex(pq_pk, pq_pk_len, pk_hex);
    utils_bin_to_hex(pq_sig, pq_sig_len, sig_hex);

    snprintf(command, command_len,
             "\"%s\" -c raccoong_v2_build_commit_tx -x %s -s %s -k %s -m %s --wif-file %s -i 0 --carrier-value 100000000 2>&1",
             such_path, base_hex, script_hex, pk_hex, sig_hex, wif_file);
    cli_output = test_run_such(command);
    if (!cli_output || !(txc_hex = test_cli_tx_hex(cli_output, "TX_C: ")))
        goto cleanup;

    txc_raw = dogecoin_malloc(strlen(txc_hex) / 2);
    if (!txc_raw) goto cleanup;
    utils_hex_to_bin(txc_hex, txc_raw, strlen(txc_hex), &txc_raw_len);
    txc = dogecoin_tx_new();
    if (!txc || !dogecoin_tx_deserialize(txc_raw, txc_raw_len, txc, &consumed) ||
        consumed != txc_raw_len)
        goto cleanup;
    if (dogecoin_tx_sign_input(txc, prev_script, sender_key, 0,
                               SIGHASH_ALL, NULL, NULL, NULL) != DOGECOIN_SIGN_OK)
        goto cleanup;
    dogecoin_free(txc_hex);
    txc_hex = test_tx_to_hex(txc);
    if (!txc_hex) goto cleanup;

    uint256_t txc_hash;
    dogecoin_tx_hash(txc, txc_hash);
    if (txc->vout->len <= tx_base->vout->len + 1) goto cleanup;
    size_t carrier_count = txc->vout->len - tx_base->vout->len - 1;
    txr_template = dogecoin_tx_new();
    if (!txr_template || carrier_count == 0) goto cleanup;
    for (size_t i = 0; i < carrier_count; ++i) {
        dogecoin_tx_in* input = dogecoin_tx_in_new();
        if (!input) goto cleanup;
        input->script_sig = cstr_new_sz(0);
        memcpy(input->prevout.hash, txc_hash, sizeof(txc_hash));
        input->prevout.n = (uint32_t)(tx_base->vout->len + 1 + i);
        if (!input->script_sig || !vector_add(txr_template->vin, input)) {
            dogecoin_tx_in_free(input);
            goto cleanup;
        }
    }
    if (!dogecoin_tx_add_p2pkh_out(txr_template, 100000000, &sender_pub))
        goto cleanup;

    char* txr_template_hex = test_tx_to_hex(txr_template);
    if (!txr_template_hex) goto cleanup;
    size_t reveal_command_len = strlen(such_path) + strlen(txc_hex) +
                                strlen(script_hex) + strlen(pk_hex) +
                                strlen(sig_hex) + strlen(txr_template_hex) + 512;
    char* reveal_command = dogecoin_malloc(reveal_command_len);
    if (!reveal_command) {
        dogecoin_free(txr_template_hex);
        goto cleanup;
    }
    snprintf(reveal_command, reveal_command_len,
             "\"%s\" -c raccoong_v2_build_reveal_tx -x %s -s %s -k %s -m %s --wif-file %s -i 0 --txr-template %s 2>&1",
             such_path, txc_hex, script_hex, pk_hex, sig_hex, wif_file,
             txr_template_hex);
    if (cli_output) cstr_free(cli_output, true);
    cli_output = test_run_such(reveal_command);
    dogecoin_free(reveal_command);
    dogecoin_free(txr_template_hex);
    if (!cli_output || !(txr_hex = test_cli_tx_hex(cli_output, "TX_R: ")))
        goto cleanup;

    size_t txr_raw_len = 0;
    uint8_t* txr_raw = dogecoin_malloc(strlen(txr_hex) / 2);
    if (!txr_raw) goto cleanup;
    utils_hex_to_bin(txr_hex, txr_raw, strlen(txr_hex), &txr_raw_len);
    txr = dogecoin_tx_new();
    consumed = 0;
    ok = txr && dogecoin_tx_deserialize(txr_raw, txr_raw_len, txr, &consumed) &&
         consumed == txr_raw_len &&
         dogecoin_pqc_carrier_v2_verify(txc, txr, prev_script, 100, 1, 101, 0, NULL);
    dogecoin_free(txr_raw);

cleanup:
    if (cli_output) cstr_free(cli_output, true);
    if (txc) dogecoin_tx_free(txc);
    if (txr_template) dogecoin_tx_free(txr_template);
    if (txr) dogecoin_tx_free(txr);
    if (txc_raw) dogecoin_free(txc_raw);
    if (base_hex) dogecoin_free(base_hex);
    if (script_hex) dogecoin_free(script_hex);
    if (pk_hex) dogecoin_free(pk_hex);
    if (sig_hex) dogecoin_free(sig_hex);
    if (command) dogecoin_free(command);
    if (txc_hex) dogecoin_free(txc_hex);
    if (txr_hex) dogecoin_free(txr_hex);
    unlink(wif_file);
    dogecoin_mem_zero(sender_wif, sizeof(sender_wif));
    return ok;
}
#endif

static void test_pqc_v2_builders(void)
{
    dogecoin_key key;
    dogecoin_pubkey pub;
    dogecoin_privkey_init(&key);
    u_assert_true(dogecoin_privkey_gen(&key));
    dogecoin_pubkey_init(&pub);
    dogecoin_pubkey_from_key(&key, &pub);

    dogecoin_tx* base = dogecoin_tx_new();
    dogecoin_tx_in* base_in = dogecoin_tx_in_new();
    base_in->script_sig = cstr_new_sz(0);
    u_assert_true(vector_add(base->vin, base_in));
    u_assert_true(dogecoin_tx_add_p2pkh_out(base, 5000000000, &pub));
    dogecoin_tx_out* base_out = vector_idx(base->vout, 0);
    uint8_t sighash[32];
    u_assert_true(dogecoin_tx_sighash32(base, base_out->script_pubkey, 0,
                                        SIGHASH_ALL, sighash));

    uint8_t *pq_pk = NULL, *pq_sk = NULL, *pq_sig = NULL;
    size_t pq_pk_len = 0, pq_sk_len = 0, pq_sig_len = 0;
    u_assert_true(dogecoin_raccoong44_keypair(&pq_pk, &pq_pk_len, &pq_sk, &pq_sk_len));
    u_assert_true(dogecoin_raccoong44_sign(pq_sk, pq_sk_len, sighash,
                                           sizeof(sighash), &pq_sig, &pq_sig_len));
    u_assert_true(dogecoin_raccoong44_verify(pq_pk, pq_pk_len, sighash,
                                              sizeof(sighash), pq_sig, pq_sig_len));
    u_assert_true(pub.compressed);
    u_assert_true(dogecoin_ecc_verify_pubkey(pub.pubkey, true));
    uint160_t sender_hash;
    dogecoin_pubkey_get_hash160(&pub, sender_hash);
    u_assert_true(memcmp(sender_hash, (const uint8_t*)base_out->script_pubkey->str + 3, 20) == 0);
    dogecoin_tx* base_copy = dogecoin_tx_new();
    dogecoin_tx_copy(base_copy, base);
    uint8_t copied_sighash[32];
    u_assert_true(dogecoin_tx_sighash32(base_copy, base_out->script_pubkey, 0,
                                        SIGHASH_ALL, copied_sighash));
    u_assert_true(memcmp(sighash, copied_sighash, sizeof(sighash)) == 0);
    dogecoin_tx_free(base_copy);

    const uint8_t tag4[4] = {'R', 'C', 'G', '4'};
    dogecoin_tx* txc = NULL;
    u_assert_true(dogecoin_pqc_carrier_v2_build_commit_tx(
        base, base_out->script_pubkey, tag4, 0, 100000000, &pub,
        pq_pk, pq_pk_len, pq_sig, pq_sig_len, &txc));
    u_assert_int_eq(dogecoin_tx_sign_input(txc, base_out->script_pubkey, &key, 0,
                                           SIGHASH_ALL, NULL, NULL, NULL),
                    DOGECOIN_SIGN_OK);

    size_t carrier_count = txc->vout->len - base->vout->len - 1;
    uint256_t txid;
    dogecoin_tx_hash(txc, txid);
    dogecoin_tx* txr_template = dogecoin_tx_new();
    for (size_t i = 0; i < carrier_count; ++i) {
        dogecoin_tx_in* in = dogecoin_tx_in_new();
        in->script_sig = cstr_new_sz(0);
        memcpy(in->prevout.hash, txid, sizeof(txid));
        in->prevout.n = (uint32_t)(base->vout->len + 1 + i);
        u_assert_true(vector_add(txr_template->vin, in));
    }
    u_assert_true(dogecoin_tx_add_p2pkh_out(txr_template, 100000000, &pub));
    dogecoin_tx* txr = NULL;
    u_assert_true(dogecoin_pqc_carrier_v2_build_reveal_tx(
        txc, txr_template, base_out->script_pubkey, tag4, 0, &key,
        pq_pk, pq_pk_len, pq_sig, pq_sig_len, &txr));
    u_assert_true(dogecoin_pqc_carrier_v2_verify(
        txc, txr, base_out->script_pubkey, 100, 1, 101, 0, NULL));

    uint8_t extracted_tag[4], commitment[32], expected_commitment[32];
    uint8_t *extracted_pk = NULL, *extracted_sig = NULL;
    size_t extracted_pk_len = 0, extracted_sig_len = 0;
    u_assert_true(dogecoin_pqc_carrier_v2_extract(
        txr, extracted_tag, &extracted_pk, &extracted_pk_len,
        &extracted_sig, &extracted_sig_len, commitment));
    u_assert_true(dogecoin_raccoong44_commit_bytes(
        pq_pk, pq_pk_len, pq_sig, pq_sig_len, expected_commitment));
    u_assert_true(memcmp(extracted_tag, tag4, sizeof(tag4)) == 0);
    u_assert_true(extracted_pk_len == pq_pk_len && extracted_sig_len == pq_sig_len);
    u_assert_true(memcmp(extracted_pk, pq_pk, pq_pk_len) == 0);
    u_assert_true(memcmp(extracted_sig, pq_sig, pq_sig_len) == 0);
    u_assert_true(memcmp(commitment, expected_commitment, sizeof(commitment)) == 0);
#if !defined(_WIN32)
    u_assert_true(test_pqc_v2_cli_roundtrip(
        base, base_out->script_pubkey, &key, pq_pk, pq_pk_len, pq_sig, pq_sig_len));
#endif

    dogecoin_mem_zero(pq_sk, pq_sk_len);
    dogecoin_free(pq_pk);
    dogecoin_free(pq_sk);
    dogecoin_free(pq_sig);
    dogecoin_free(extracted_pk);
    dogecoin_free(extracted_sig);
    dogecoin_tx_free(base);
    dogecoin_tx_free(txc);
    dogecoin_tx_free(txr_template);
    dogecoin_tx_free(txr);
    dogecoin_privkey_cleanse(&key);
}
#endif

/*
 * Transaction API tests (UTXO build/sign) plus optional Falcon-512 commit test.
 */
void test_transaction()
{
#if defined(USE_LIBOQS) || defined(USE_RACCOON_G)
    test_pqc_v2_canonical_chunks();
#endif
#ifdef USE_LIBOQS
    test_pqc_v2_reveal();
#endif
#ifdef USE_RACCOON_G
    test_pqc_v2_builders();
#endif
    // internal keys
    char* private_key_wif = "ci5prbqz7jXyFPVWKkHhPq4a9N8Dag3TpeRfuqqC2Nfr7gSqx1fy";
    char* public_key_hex = "031dc1e49cfa6ae15edd6fa871a91b1f768e6f6cab06bf7a87ac0d8beb9229075b";
    char* internal_p2pkh_address = "noxKJyGPugPRN4wqvrwsrtYXuQCk7yQEsy";
    char* utxo_scriptpubkey = "76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac";

    // external keys
    char* external_p2pkh_address = "nbGfXLskPh7eM1iG5zz5EfDkkNTo9TRmde";

    // our raw hexadecimal transaction step by step
    const char* unsigned_single_utxo_hexadecimal_transaction = "0100000001746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b40100000000ffffffff0000000000";
    const char* unsigned_double_utxo_hexadecimal_transaction = "0100000002746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b40100000000ffffffffe216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b11420100000000ffffffff0000000000";
    const char* unsigned_double_utxo_single_output_hexadecimal_transaction = "0100000002746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b40100000000ffffffffe216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b11420100000000ffffffff010065cd1d000000001976a9144da2f8202789567d402f7f717c01d98837e4325488ac00000000";
    const char* unsigned_hexadecimal_transaction = "0100000002746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b40100000000ffffffffe216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b11420100000000ffffffff020065cd1d000000001976a9144da2f8202789567d402f7f717c01d98837e4325488ac30b4b529000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac00000000";
    const char* expected_single_input_signed_transaction = "0100000002746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b4010000006b48304502210090bddac300243d16dca5e38ab6c80d5848e0d710d77702223bacd6682654f6fe02201b5c2e8b1143d8a807d604dc18068b4278facce561c302b0c66a4f2a5a4aa66f0121031dc1e49cfa6ae15edd6fa871a91b1f768e6f6cab06bf7a87ac0d8beb9229075bffffffffe216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b11420100000000ffffffff020065cd1d000000001976a9144da2f8202789567d402f7f717c01d98837e4325488ac30b4b529000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac00000000";
    const char* expected_signed_raw_hexadecimal_transaction = "0100000002746007aed61e8531faba1af6610f10a5422c70a2a7eb6ffb51cb7a7b7b5e45b4010000006b48304502210090bddac300243d16dca5e38ab6c80d5848e0d710d77702223bacd6682654f6fe02201b5c2e8b1143d8a807d604dc18068b4278facce561c302b0c66a4f2a5a4aa66f0121031dc1e49cfa6ae15edd6fa871a91b1f768e6f6cab06bf7a87ac0d8beb9229075bffffffffe216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b1142010000006a47304402200e19c2a66846109aaae4d29376040fc4f7af1a519156fe8da543dc6f03bb50a102203a27495aba9eead2f154e44c25b52ccbbedef084f0caf1deedaca87efd77e4e70121031dc1e49cfa6ae15edd6fa871a91b1f768e6f6cab06bf7a87ac0d8beb9229075bffffffff020065cd1d000000001976a9144da2f8202789567d402f7f717c01d98837e4325488ac30b4b529000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac00000000";
    const char* expected_single_utxo_signed_transaction = "0100000001e216461c60c629333ac6b40d29b5b0b6d0ce241aea5903cf4329fc65dc3b1142010000006b483045022100e22ad3aba33c15a6f24f68c059369c9d6d4e8bc9a76af5ef589e483fa0c14ce202206cfacacf81f97766a3451df6bd073482fbeba379d441120ce3d13ee4cf154ec10121031dc1e49cfa6ae15edd6fa871a91b1f768e6f6cab06bf7a87ac0d8beb9229075bffffffff019810993b000000001976a9144da2f8202789567d402f7f717c01d98837e4325488ac00000000";

    // we will begin by deserializing the 2 raw hexadecimal transactions from dogecoin core as assigned below (raw_hexadecimal_transaction_from_tx_worth_2_dogecoin, raw_hexadecimal_transaction_from_tx_worth_10_dogecoin) which contain the utxos we intended to spend. the assertions are interspersed within each corresponding JSON response from dogecoin core to make cross referencing the validity of our assertions containing the deserialized data easier. this is intended to provide proof that the data we used to create our first valid and accepted dogecoin testnet transaction with the variables in this test is legitimate:

    char* utxo_txid_from_tx_worth_2_dogecoin = "b4455e7b7b7acb51fb6feba7a2702c42a5100f61f61abafa31851ed6ae076074";
    const char* raw_hexadecimal_transaction_from_tx_worth_2_dogecoin = "0100000001e298a076ea26489c4ea60b34cb79a386a16aeef17cd646e9bdc3e4486b4abadf0100000068453042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0012102ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14feffffff02208d360b890000001976a914a4a942c99c94522a025b2b8cfd2edd149fb4995488ac00c2eb0b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac96fe3700";
    int utxo_previous_output_index_from_tx_worth_2_dogecoin = 1;

    dogecoin_tx* tx_worth_2 = dogecoin_tx_new();

    uint8_t* data_bin_2 = dogecoin_malloc(strlen(raw_hexadecimal_transaction_from_tx_worth_2_dogecoin) / 2 + 1);
    size_t outlength_2 = 0;
    // convert raw_hexadecimal_transaction_from_tx_worth_2_dogecoin to byte array to dogecoin_tx and if it fails free from memory
    utils_hex_to_bin(raw_hexadecimal_transaction_from_tx_worth_2_dogecoin, data_bin_2, strlen(raw_hexadecimal_transaction_from_tx_worth_2_dogecoin), &outlength_2);

    if (!dogecoin_tx_deserialize(data_bin_2, outlength_2, tx_worth_2, NULL)) {
        // free dogecoin_tx
        printf("deserializing tx_worth_2 failed\n");
        dogecoin_tx_free(tx_worth_2);
    }
    // free byte array
    dogecoin_free(data_bin_2);

    // below is the JSON response from dogecoin cores RPC method `getrawtransaction` but by appending true to the end we receive the data in JSON format as oppose to raw hexadecimal format:

    // > dogecoin-cli getrawtransaction b4455e7b7b7acb51fb6feba7a2702c42a5100f61f61abafa31851ed6ae076074 true
    // {
    //   "hex": "0100000001e298a076ea26489c4ea60b34cb79a386a16aeef17cd646e9bdc3e4486b4abadf0100000068453042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0012102ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14feffffff02208d360b890000001976a914a4a942c99c94522a025b2b8cfd2edd149fb4995488ac00c2eb0b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac96fe3700",
    u_assert_str_eq("0100000001e298a076ea26489c4ea60b34cb79a386a16aeef17cd646e9bdc3e4486b4abadf0100000068453042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0012102ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14feffffff02208d360b890000001976a914a4a942c99c94522a025b2b8cfd2edd149fb4995488ac00c2eb0b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac96fe3700", raw_hexadecimal_transaction_from_tx_worth_2_dogecoin);
    //   "txid": "b4455e7b7b7acb51fb6feba7a2702c42a5100f61f61abafa31851ed6ae076074",
        u_assert_str_eq("b4455e7b7b7acb51fb6feba7a2702c42a5100f61f61abafa31851ed6ae076074", utxo_txid_from_tx_worth_2_dogecoin);
    //   "hash": "b4455e7b7b7acb51fb6feba7a2702c42a5100f61f61abafa31851ed6ae076074",
    //   "size": 223,
    //   "vsize": 223,
    //   "version": 1,
        u_assert_int_eq(1, tx_worth_2->version);
    //   "locktime": 3669654,
        u_assert_int_eq(3669654, tx_worth_2->locktime);
        dogecoin_tx_in* tx_in_2 = vector_idx(tx_worth_2->vin, 0);
    //   "vin": [
    //     {
            char* reversed_txid = utils_uint8_to_hex(tx_in_2->prevout.hash, sizeof(tx_in_2->prevout.hash));
            utils_reverse_hex(reversed_txid, 64);
    //       "txid": "dfba4a6b48e4c3bde946d67cf1ee6aa186a379cb340ba64e9c4826ea76a098e2",
            u_assert_str_eq("dfba4a6b48e4c3bde946d67cf1ee6aa186a379cb340ba64e9c4826ea76a098e2", reversed_txid);
    //       "vout": 1,
            u_assert_int_eq(1, tx_in_2->prevout.n);
    //       "scriptSig": {
    //         "asm": "3042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0[ALL] 02ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14",
    //         "hex": "453042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0012102ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14"
                u_assert_str_eq("453042021e623cf9ebc2e2736343827c2dda22a85c41347d5fe17e4a1dfa57ebb3eb0e022075baa343944021a24a8a99c5a90b3af2fd47b92bd1e1fe0f7dc1a5cb95086df0012102ac1447c59fd7b96cee31e4a22ec051cf393d76bc3f275bcd5aa7580377d32e14", utils_uint8_to_hex((const uint8_t *)tx_in_2->script_sig->str, tx_in_2->script_sig->len));
    //       },
    //       "sequence": 4294967294
            uint8_t* sequence = (uint8_t *)4294967294;
            u_assert_str_eq(utils_uint8_to_hex((const uint8_t *)&sequence, strlen((const char *)(const uint8_t *)&sequence)), utils_uint8_to_hex((const uint8_t *)&tx_in_2->sequence, strlen((const char *)(const uint8_t *)&tx_in_2->sequence)));
    //     }
    //   ],
    //   "vout": [
    //     {
    //       "value": 5885.98644000,
            dogecoin_tx_out* tx_out = vector_idx(tx_worth_2->vout, 0);
            char dogecoin[21];
            dogecoin_mem_zero(dogecoin, sizeof(dogecoin));
            koinu_to_coins_str(tx_out->value, dogecoin, sizeof(dogecoin));
            u_assert_str_eq(dogecoin, "5885.98644000");
    //       "n": 0,
    //       "scriptPubKey": {
    //         "asm": "OP_DUP OP_HASH160 a4a942c99c94522a025b2b8cfd2edd149fb49954 OP_EQUALVERIFY OP_CHECKSIG",
    //         "hex": "76a914a4a942c99c94522a025b2b8cfd2edd149fb4995488ac",
                u_assert_str_eq("76a914a4a942c99c94522a025b2b8cfd2edd149fb4995488ac", utils_uint8_to_hex((const uint8_t *)tx_out->script_pubkey->str, tx_out->script_pubkey->len));
    //         "reqSigs": 1,
    //         "type": "pubkeyhash",
    //         "addresses": [
    //           "njCorBdd1TZxHzDGQgnRqA8UTLforArtQn"
    //         ]
    //       }
    //     },
    //     {
    //       "value": 2.00000000,
    //       "n": 1,
            tx_out = vector_idx(tx_worth_2->vout, 1);
            koinu_to_coins_str(tx_out->value, (char*)dogecoin, sizeof(dogecoin));
            u_assert_str_eq((char*)dogecoin, "2.00000000");
    //       "scriptPubKey": {
    //         "asm": "OP_DUP OP_HASH160 d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c OP_EQUALVERIFY OP_CHECKSIG",
    //         "hex": "76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac",
                u_assert_str_eq("76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac", utxo_scriptpubkey);
                u_assert_str_eq("76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac", utils_uint8_to_hex((const uint8_t *)tx_out->script_pubkey->str, tx_out->script_pubkey->len));
    //         "reqSigs": 1,
    //         "type": "pubkeyhash",
    //         "addresses": [
    //           "noxKJyGPugPRN4wqvrwsrtYXuQCk7yQEsy"
    //         ]
    //       }
    //     }
    //   ],
        dogecoin_tx_free(tx_worth_2);
    //   "blockhash": "69960ffcd0194ee7578c9ad49d89aef1eb2074bbbceb201344c386462d53344f",
    //   "confirmations": 25192,
    //   "time": 1647548015,
    //   "blocktime": 1647548015
    // }
    // ---------------------------------------------------------------- end 1st transaction data validation----------------------------------------------------------------


    char* utxo_txid_from_tx_worth_10_dogecoin = "42113bdc65fc2943cf0359ea1a24ced0b6b0b5290db4c63a3329c6601c4616e2";
    const char* raw_hexadecimal_transaction_from_tx_worth_10_dogecoin = "01000000011b557be8ca232244085641b91d6a587ebaf227d7dd1db4c578b3a3878ac2c676010000006a4730440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d70121024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4abfeffffff02600c39fab91400001976a9141476c35e582eb198e1a28c455005a70c6869586888ac00ca9a3b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac95fe3700";
    int utxo_previous_output_index_from_tx_worth_10_dogecoin = 1;

    dogecoin_tx* tx_worth_10 = dogecoin_tx_new();
    uint8_t* data_bin_10 = dogecoin_malloc(strlen(raw_hexadecimal_transaction_from_tx_worth_10_dogecoin));
    size_t outlength_10 = 0;

    // convert incomingrawtx to byte array to dogecoin_tx and if it fails free from memory
    utils_hex_to_bin(raw_hexadecimal_transaction_from_tx_worth_10_dogecoin, data_bin_10, strlen(raw_hexadecimal_transaction_from_tx_worth_10_dogecoin), &outlength_10);
    if (!dogecoin_tx_deserialize(data_bin_10, outlength_10, tx_worth_10, NULL)) {
        // free dogecoin_tx
        dogecoin_tx_free(tx_worth_10);
    }
    // free byte array
    dogecoin_free(data_bin_10);

    // dogecoin-cli getrawtransaction 42113bdc65fc2943cf0359ea1a24ced0b6b0b5290db4c63a3329c6601c4616e2 true
    // {
    //   "hex": "01000000011b557be8ca232244085641b91d6a587ebaf227d7dd1db4c578b3a3878ac2c676010000006a4730440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d70121024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4abfeffffff02600c39fab91400001976a9141476c35e582eb198e1a28c455005a70c6869586888ac00ca9a3b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac95fe3700",
    u_assert_str_eq("01000000011b557be8ca232244085641b91d6a587ebaf227d7dd1db4c578b3a3878ac2c676010000006a4730440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d70121024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4abfeffffff02600c39fab91400001976a9141476c35e582eb198e1a28c455005a70c6869586888ac00ca9a3b000000001976a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac95fe3700", raw_hexadecimal_transaction_from_tx_worth_10_dogecoin);
    //   "txid": "42113bdc65fc2943cf0359ea1a24ced0b6b0b5290db4c63a3329c6601c4616e2",
        u_assert_str_eq("42113bdc65fc2943cf0359ea1a24ced0b6b0b5290db4c63a3329c6601c4616e2", utxo_txid_from_tx_worth_10_dogecoin);
    //   "hash": "42113bdc65fc2943cf0359ea1a24ced0b6b0b5290db4c63a3329c6601c4616e2",
    //   "size": 225,
    //   "vsize": 225,
    //   "version": 1,
        u_assert_int_eq(1, tx_worth_10->version);
    //   "locktime": 3669653,
        u_assert_int_eq(3669653, tx_worth_10->locktime);
    //   "vin": [
        dogecoin_tx_in* tx_in_10 = vector_idx(tx_worth_10->vin, 0);
    //     {
            reversed_txid = utils_uint8_to_hex(tx_in_10->prevout.hash, sizeof(tx_in_10->prevout.hash));
            utils_reverse_hex(reversed_txid, 64);
    //       "txid": "76c6c28a87a3b378c5b41dddd727f2ba7e586a1db9415608442223cae87b551b",
            u_assert_str_eq("76c6c28a87a3b378c5b41dddd727f2ba7e586a1db9415608442223cae87b551b", reversed_txid);
    //       "vout": 1,
            u_assert_int_eq(1, tx_in_10->prevout.n);
    //       "scriptSig": {
    //         "asm": "30440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d7[ALL] 024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4ab",
    //         "hex": "4730440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d70121024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4ab"
                u_assert_str_eq("4730440220739ee157e98f60eda768fb473168fb6b25878572e9aaa9d2593ef1217291558e02206d0da7f862571f6826d5cacea408445b934c1191cde77c46e146ad8b867250d70121024b67a792594a459d525d50dd4d4fb21a792c0241596d522ed627cabf0ed3d4ab", utils_uint8_to_hex((const uint8_t *)tx_in_10->script_sig->str, tx_in_10->script_sig->len));
    //       },
    //       "sequence": 4294967294
            sequence = (uint8_t *)4294967294;
            u_assert_str_eq(utils_uint8_to_hex((const uint8_t *)&sequence, strlen((const char *)(const uint8_t *)&sequence)), utils_uint8_to_hex((const uint8_t *)&tx_in_10->sequence, strlen((const char *)(const uint8_t *)&tx_in_10->sequence)));
    //     }
    //   ],
    //   "vout": [
    //     {
    //       "value": 227889.99548000,
    //       "n": 0,
            dogecoin_tx_out* tx_out_10 = vector_idx(tx_worth_10->vout, 0);
            koinu_to_coins_str(tx_out_10->value, (char*)dogecoin, sizeof(dogecoin));
            u_assert_str_eq((char*)dogecoin, "227889.99548000");
    //       "scriptPubKey": {
    //         "asm": "OP_DUP OP_HASH160 1476c35e582eb198e1a28c455005a70c68695868 OP_EQUALVERIFY OP_CHECKSIG",
    //         "hex": "76a9141476c35e582eb198e1a28c455005a70c6869586888ac",
                u_assert_str_eq("76a9141476c35e582eb198e1a28c455005a70c6869586888ac", utils_uint8_to_hex((const uint8_t *)tx_out_10->script_pubkey->str, tx_out_10->script_pubkey->len));
    //         "reqSigs": 1,
    //         "type": "pubkeyhash",
    //         "addresses": [
    //           "nW4N3v84cSn1eeH5mVTDeqzqrNGvTXNUb7"
    //         ]
    //       }
    //     },
    //     {
    //       "value": 10.00000000,
    //       "n": 1,
            tx_out_10 = vector_idx(tx_worth_10->vout, 1);
            koinu_to_coins_str(tx_out_10->value, (char*)dogecoin, sizeof(dogecoin));
            u_assert_str_eq((char*)dogecoin, "10.00000000");
    //       "scriptPubKey": {
    //         "asm": "OP_DUP OP_HASH160 d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c OP_EQUALVERIFY OP_CHECKSIG",
    //         "hex": "76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac",
                u_assert_str_eq("76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac", utils_uint8_to_hex((const uint8_t *)tx_out_10->script_pubkey->str, tx_out_10->script_pubkey->len));
    //         "reqSigs": 1,
    //         "type": "pubkeyhash",
    //         "addresses": [
    //           "noxKJyGPugPRN4wqvrwsrtYXuQCk7yQEsy"
    //         ]
    //       }
    //     }
    //   ],
        dogecoin_tx_free(tx_worth_10);
    //   "blockhash": "69960ffcd0194ee7578c9ad49d89aef1eb2074bbbceb201344c386462d53344f",
    //   "confirmations": 25358,
    //   "time": 1647548015,
    //   "blocktime": 1647548015
    // }
    // ---------------------------------------------------------------- end 2nd transaction data validation----------------------------------------------------------------


    // -------------------------------- address validation --------------------------------

    // prove internal p2pkh was derived from private key in wif format which
    // validates libdogecoins addressing functionality as both were generated by dogecoin core:
    u_assert_int_eq(verifyPrivPubKeypair(private_key_wif, internal_p2pkh_address, true), 1);

    // prove internal p2pkh address was derived from public key hex:

    char p2pkh_pubkey_internal[P2PKHLEN];
    dogecoin_pubkey pubkeytx;
    dogecoin_pubkey_init(&pubkeytx);
    pubkeytx.compressed = true;

    // convert our public key hex to byte array:
    uint8_t* pubkeydat = utils_hex_to_uint8(public_key_hex);

    // copy byte array pubkeydat to dogecoin_pubkey.pubkey:
    memcpy(pubkeytx.pubkey, pubkeydat, strlen(public_key_hex) / 2);

    // derive p2pkh address from new injected dogecoin_pubkey with known hexadecimal public key:
    dogecoin_pubkey_getaddr_p2pkh(&pubkeytx, &dogecoin_chainparams_test, (char*)p2pkh_pubkey_internal);

    // assert the p2pkh address we just generated matches the one from dogecoin core:
    u_assert_str_eq(internal_p2pkh_address, (char*)p2pkh_pubkey_internal);

    // validate p2pkh we will send 5 dogecoin to:
    u_assert_int_eq(verifyP2pkhAddress(external_p2pkh_address, strlen(external_p2pkh_address)), 1);

    dogecoin_pubkey_cleanse(&pubkeytx);
    // -------------------------------- transaction generation & validation --------------------------------

    // ----------------------------------------------------------------
    // test building transaction with multiple inputs and signing with sign_transaction:

    // instantiate a new working_transaction object by calling start_transaction()
    // which passes back index and stores in index variable
    int working_transaction_index = start_transaction();

    // add 1st input worth 2 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_2_dogecoin, utxo_previous_output_index_from_tx_worth_2_dogecoin), 1);

    // add 2nd input worth 10 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);

    // add output to transaction which is amount and address we are sending to:
    u_assert_int_eq(add_output(working_transaction_index, external_p2pkh_address, "5"), 1);

    // confirm total output value equals total utxo input value minus transaction fee
    // validate external p2pkh address by converting script hash to p2pkh and asserting equal:
    char* raw_hexadecimal_transaction  = finalize_transaction(working_transaction_index, external_p2pkh_address, ".00226", "12.0", internal_p2pkh_address);

    u_assert_int_eq(sign_transaction(working_transaction_index, utxo_scriptpubkey, private_key_wif), 1);
    u_assert_str_eq(get_raw_transaction(working_transaction_index), expected_signed_raw_hexadecimal_transaction);

    // ----------------------------------------------------------------
    // test building transaction with single input and signing with sign_transaction:

    // instantiate a new working_transaction object by calling start_transaction()
    // which passes back index and stores in index variable
    working_transaction_index = start_transaction();

    // add 2nd input worth 10 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);

    // add output to transaction which is amount and address we are sending to:
    u_assert_int_eq(add_output(working_transaction_index, external_p2pkh_address, "9.99887"), 1);

    // confirm total output value equals total utxo input value minus transaction fee
    // validate external p2pkh address by converting script hash to p2pkh and asserting equal:
    raw_hexadecimal_transaction  = finalize_transaction(working_transaction_index, external_p2pkh_address, ".00113", "10.0", internal_p2pkh_address);

    u_assert_int_eq(sign_transaction(working_transaction_index, utxo_scriptpubkey, private_key_wif), 1);
    u_assert_str_eq(get_raw_transaction(working_transaction_index), expected_single_utxo_signed_transaction);

    // ----------------------------------------------------------------
    // test the thread-safe index API (_ts variants) against a dedicated
    // thread-safe transaction context. The working transaction is mutex-bearing
    // (built via new_transaction_ts -> dogecoin_tx_new_ts), so add_utxo_ts /
    // add_output_ts / finalize_transaction_ts exercise the underlying
    // dogecoin_tx_add_input_ts / dogecoin_tx_add_output_ts / dogecoin_tx_finalize_ts
    // primitives and must produce byte-identical output to the non-_ts path.
    //
    // Build the reference (unsigned) transaction through the non-_ts index API
    // and snapshot it (utils_uint8_to_hex returns a shared static buffer, so the
    // result must be copied before any further serialization overwrites it):

    int ref_index = start_transaction();
    u_assert_int_eq(add_utxo(ref_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);
    u_assert_int_eq(add_output(ref_index, external_p2pkh_address, "9.99887"), 1);
    char* ref_finalized = finalize_transaction(ref_index, external_p2pkh_address, ".00113", "10.0", internal_p2pkh_address);
    u_assert_not_null(ref_finalized);
    char ref_unsigned_hex[512];
    /* The assertion above the strcpy did bound this, but only because
       u_assert_true expands to a macro containing `return` -- so the safety
       lived in control flow a reader has to know about, and would vanish
       silently if that macro ever stopped returning. Copy a measured length
       instead; the assertion stays for the diagnostic. */
    size_t ref_len = strlen(ref_finalized);
    u_assert_true(ref_len < sizeof(ref_unsigned_hex));
    if (ref_len >= sizeof(ref_unsigned_hex)) {
        ref_len = sizeof(ref_unsigned_hex) - 1;
    }
    memcpy(ref_unsigned_hex, ref_finalized, ref_len);
    ref_unsigned_hex[ref_len] = '\0';
    clear_transaction(ref_index);

    // Build the same transaction through the thread-safe index API on its own context:
    dogecoin_transaction_context* ts_ctx = dogecoin_transaction_context_new();
    u_assert_not_null(ts_ctx);

    int ts_index = start_transaction_ts(ts_ctx);

    // add the single 10 dogecoin input through the thread-safe primitive:
    u_assert_int_eq(add_utxo_ts(ts_ctx, ts_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);

    // add the output through the thread-safe primitive:
    u_assert_int_eq(add_output_ts(ts_ctx, ts_index, external_p2pkh_address, "9.99887"), 1);

    // finalize through the thread-safe primitive and confirm identical bytes:
    char* ts_finalized = finalize_transaction_ts(ts_ctx, ts_index, external_p2pkh_address, ".00113", "10.0", internal_p2pkh_address);
    u_assert_not_null(ts_finalized);
    u_assert_str_eq(ts_finalized, ref_unsigned_hex);

    // get_raw_transaction_ts must return the same serialized hex:
    u_assert_str_eq(get_raw_transaction_ts(ts_ctx, ts_index), ref_unsigned_hex);

    // clear_transaction_ts removes the entry from the thread-safe context:
    clear_transaction_ts(ts_ctx, ts_index);
    u_assert_is_null(get_raw_transaction_ts(ts_ctx, ts_index));

    dogecoin_transaction_context_free(ts_ctx);

    // ----------------------------------------------------------------
    // regression: registry ids must never be reused. Under the old
    // HASH_COUNT()+1 scheme, removing an entry let the next start_transaction
    // mint the id of a still-live entry, which add_transaction_locked() then
    // evicted via HASH_REPLACE (silent data loss; a use-after-free for any
    // concurrent find_transaction_ts() holder). With monotonic ids the third
    // entry must get a fresh id and the second must survive.
    {
        dogecoin_transaction_context* rc = dogecoin_transaction_context_new();
        u_assert_not_null(rc);
        int r1 = start_transaction_ts(rc);
        int r2 = start_transaction_ts(rc);
        u_assert_true(r1 > 0 && r2 > 0 && r1 != r2);

        working_transaction* w1 = find_transaction_ts(rc, r1);
        u_assert_not_null(w1);
        remove_transaction_ts(rc, w1);
        release_transaction_ts(rc, w1);
        u_assert_int_eq(get_transaction_count_ts(rc), 1);

        int r3 = start_transaction_ts(rc);
        u_assert_true(r3 != r2);                 // must not recycle r2's id
        working_transaction* w2 = find_transaction_ts(rc, r2);
        u_assert_not_null(w2);                   // r2 survived (not evicted)
        release_transaction_ts(rc, w2);          // balance the find above
        u_assert_int_eq(get_transaction_count_ts(rc), 2); // r2 and r3 coexist

        dogecoin_transaction_context_free(rc);
    }

    // ----------------------------------------------------------------
    // test store_raw_transaction:

    int working_transaction_index2 = store_raw_transaction(raw_hexadecimal_transaction);
    // Indices are opaque, never-reused handles: assert they are distinct rather
    // than adjacent. (The old HASH_COUNT()+1 scheme made consecutive ids differ
    // by exactly 1, but that recycled ids after removals and could evict live
    // entries; the registry now mints monotonic ids, so don't assume spacing.)
    u_assert_true(working_transaction_index2 > 0);
    u_assert_true(working_transaction_index2 != working_transaction_index);    u_assert_str_eq(get_raw_transaction(working_transaction_index), get_raw_transaction(working_transaction_index2));

    // ----------------------------------------------------------------
    // test clear_transaction:

    clear_transaction(working_transaction_index2);
    u_assert_is_null(get_raw_transaction(working_transaction_index2));

    // ----------------------------------------------------------------
    // test building transaction and signing with sign_raw_transaction:

    // instantiate a new working_transaction object by calling start_transaction()
    // which passes back index and stores in index variable
    working_transaction_index = start_transaction();

    // add 1st input worth 2 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_2_dogecoin, utxo_previous_output_index_from_tx_worth_2_dogecoin), 1);

    // get raw hexadecimal transaction to sign in the next steps
    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);

    u_assert_str_eq(unsigned_single_utxo_hexadecimal_transaction, raw_hexadecimal_transaction);

    // add 2nd input worth 10 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);

    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_double_utxo_hexadecimal_transaction);

    // add output to transaction which is amount and address we are sending to:
    u_assert_int_eq(add_output(working_transaction_index, external_p2pkh_address, "5"), 1);

    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_double_utxo_single_output_hexadecimal_transaction);

    // confirm total output value equals total utxo input value minus transaction fee
    // validate external p2pkh address by converting script hash to p2pkh and asserting equal:
    raw_hexadecimal_transaction = finalize_transaction(working_transaction_index, external_p2pkh_address, ".00226", "12.0", internal_p2pkh_address);

    // assert complete raw hexadecimal transaction is equal to expected unsigned_hexadecimal_transaction
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_hexadecimal_transaction);

    // sign current working transaction input index 0 of raw tx hex with script pubkey from utxo with sighash type of 1 (SIGHASH_ALL),
    // amount of 2 dogecoin represented as koinu (multiplied by 100 million) and with private key in wif format
    u_assert_int_eq(sign_raw_transaction(0, raw_hexadecimal_transaction, utxo_scriptpubkey, 1, private_key_wif), 1);

    // assert that our hexadecimal buffer (raw_hexadecimal_transaction) is equal to the expected transaction
    // with the first input signed:
    u_assert_str_eq(raw_hexadecimal_transaction, expected_single_input_signed_transaction);
    save_raw_transaction(working_transaction_index, raw_hexadecimal_transaction);
    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);

    // sign current working transaction input index 1 of raw tx hex with script pubkey from utxo with sighash type of 1 (SIGHASH_ALL),
    // amount of 10 dogecoin represented as koinu (multiplied by 100 million) and with private key in wif format
    u_assert_int_eq(sign_raw_transaction(1, raw_hexadecimal_transaction, utxo_scriptpubkey, 1, private_key_wif), 1);
    // assert that our hexadecimal bufer (raw_hexadecimal_transaction) is equal to the expected finalized
    // transaction with both inputs signed:
    u_assert_str_eq(raw_hexadecimal_transaction, expected_signed_raw_hexadecimal_transaction);

    // ----------------------------------------------------------------
    // regression: sign_raw_transaction must not write past the caller's buffer.
    // Previously it strncpy'd a fixed TO_UINT8_HEX_BUF_LEN-1 (200000) bytes into
    // incomingrawtx, overflowing any buffer sized to the input tx rather than to
    // TXHEXMAXLEN. Callers (e.g. language bindings) that pass a tightly-sized
    // buffer got heap corruption -> SIGABRT. Here we sign in place using a heap
    // buffer sized to the unsigned input plus modest headroom; under ASan this
    // call traps the regression, and the trailing canary guards a plain build.
    {
        size_t in_len   = strlen(unsigned_hexadecimal_transaction);
        size_t scratch  = in_len + 256;          // ample for signature growth
        char*  small    = dogecoin_malloc(scratch + 1);
        u_assert_not_null(small);
        memcpy(small, unsigned_hexadecimal_transaction, in_len + 1);
        small[scratch] = (char)0xAB;             // canary just past usable region

        u_assert_int_eq(sign_raw_transaction(0, small, utxo_scriptpubkey, 1, private_key_wif), 1);

        u_assert_str_eq(small, expected_single_input_signed_transaction);
        u_assert_true((unsigned char)small[scratch] == 0xAB); // canary intact
        dogecoin_free(small);
    }

    // ----------------------------------------------------------------
    // regression: a malformed WIF must fail cleanly. Previously the decode
    // failure path only freed txtmp/script and returned false when
    // strlen(privkey) > 50; a short invalid WIF leaked both allocations and
    // fell through to `return true`, reporting success on an unusable key.
    {
        char badbuf[2048];
        strcpy(badbuf, unsigned_hexadecimal_transaction);
        // short (<= 50 char) invalid WIF -- exercises the previously-leaking path
        u_assert_int_eq(sign_raw_transaction(0, badbuf, utxo_scriptpubkey, 1, "notavalidwifkey"), 0);
        // buffer must be left untouched on failure
        u_assert_str_eq(badbuf, unsigned_hexadecimal_transaction);
    }

    // ----------------------------------------------------------------
    // test building transaction and signing with sign_transaction_w_privkey:

    // instantiate a new working_transaction object by calling start_transaction()
    // which passes back index and stores in index variable
    working_transaction_index = start_transaction();

    // add 1st input worth 2 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_2_dogecoin, utxo_previous_output_index_from_tx_worth_2_dogecoin), 1);

    // get raw hexadecimal transaction to sign in the next steps
    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);

    u_assert_str_eq(unsigned_single_utxo_hexadecimal_transaction, raw_hexadecimal_transaction);

    // add 2nd input worth 10 dogecoin:
    u_assert_int_eq(add_utxo(working_transaction_index, utxo_txid_from_tx_worth_10_dogecoin, utxo_previous_output_index_from_tx_worth_10_dogecoin), 1);

    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_double_utxo_hexadecimal_transaction);

    // add output to transaction which is amount and address we are sending to:
    u_assert_int_eq(add_output(working_transaction_index, external_p2pkh_address, "5"), 1);

    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_double_utxo_single_output_hexadecimal_transaction);

    // confirm total output value equals total utxo input value minus transaction fee
    // validate external p2pkh address by converting script hash to p2pkh and asserting equal:
    raw_hexadecimal_transaction = finalize_transaction(working_transaction_index, external_p2pkh_address, ".00226", "12.0", internal_p2pkh_address);

    // assert complete raw hexadecimal transaction is equal to expected unsigned_hexadecimal_transaction
    u_assert_str_eq(raw_hexadecimal_transaction, unsigned_hexadecimal_transaction);

    // sign current working transaction input index 0 of raw tx hex with script pubkey from utxo with sighash type of 1 (SIGHASH_ALL),
    // amount of 2 dogecoin represented as koinu (multiplied by 100 million) and with private key in wif format
    u_assert_int_eq(sign_transaction_w_privkey(working_transaction_index, 0, private_key_wif), 1);
    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);

    // assert that our hexadecimal buffer (raw_hexadecimal_transaction) is equal to the expected transaction
    // with the first input signed:
    u_assert_str_eq(raw_hexadecimal_transaction, expected_single_input_signed_transaction);

    // sign current working transaction input index 1 of raw tx hex with script pubkey from utxo with sighash type of 1 (SIGHASH_ALL),
    // amount of 10 dogecoin represented as koinu (multiplied by 100 million) and with private key in wif format
    u_assert_int_eq(sign_transaction_w_privkey(working_transaction_index, 1, private_key_wif), 1);
    raw_hexadecimal_transaction = get_raw_transaction(working_transaction_index);
    // assert that our hexadecimal bufer (raw_hexadecimal_transaction) is equal to the expected finalized
    // transaction with both inputs signed:
    u_assert_str_eq(raw_hexadecimal_transaction, expected_signed_raw_hexadecimal_transaction);

    // test get_raw_transaction_ex with the working transaction index
    char* buf = malloc(TXHEXMAXLEN + 1);
    u_assert_not_null(buf);
    int len = get_raw_transaction_ex(working_transaction_index, buf, TXHEXMAXLEN + 1);
    u_assert_true(len > 0);
    u_assert_str_eq(buf, get_raw_transaction(working_transaction_index));
    dogecoin_free(buf);

    // test sign_raw_transaction_ex (two-step) on the unsigned two-input TX
    size_t needed = 0;

    // query required size
    u_assert_int_eq(sign_raw_transaction_ex(0, unsigned_hexadecimal_transaction, NULL, &needed, utxo_scriptpubkey, 1, private_key_wif), 1);

    // allocate and sign
    char* out = malloc(needed);
    u_assert_not_null(out);
    u_assert_int_eq(sign_raw_transaction_ex(0, unsigned_hexadecimal_transaction, out, &needed, utxo_scriptpubkey, 1, private_key_wif), 1);

    // must match the expected single-input signed TX
    u_assert_str_eq(out, expected_single_input_signed_transaction);
    dogecoin_free(out);

    // ----------------------------------------------------------------
    // test conversion from p2pkh to script hash and back

    char* res = dogecoin_malloc(SCRIPTPUBKEYLEN);
    char p2pkh_address[P2PKHLEN];
    u_assert_int_eq(dogecoin_p2pkh_address_to_pubkey_hash(internal_p2pkh_address, res), 1);
    u_assert_str_eq(res, utxo_scriptpubkey);

    /* The declared output size is the contract downstream bindings size from, so
       exercise it exactly: an allocation of SCRIPTPUBKEYLEN must hold the result. */
    u_assert_int_eq((int)strlen(res), SCRIPTPUBKEYLEN - 1);

    u_assert_true(getAddrFromScriptPubKey(res, isTestnetFromB58Prefix(internal_p2pkh_address), p2pkh_address));
    u_assert_str_eq(p2pkh_address, internal_p2pkh_address);

    u_assert_int_eq(dogecoin_p2pkh_address_to_pubkey_hash(external_p2pkh_address, res), 1);
    u_assert_str_not_eq(res, utxo_scriptpubkey);

    u_assert_true(getAddrFromScriptPubKey(res, isTestnetFromB58Prefix(external_p2pkh_address), p2pkh_address));
    u_assert_str_eq(p2pkh_address, external_p2pkh_address);
    dogecoin_free(res);

    /* Same call against a buffer sized from the header, with a guard right behind
       it, so an over-long write is caught without a sanitizer. */
    struct { char script[SCRIPTPUBKEYLEN]; unsigned char guard[8]; } bounded;
    dogecoin_mem_zero(&bounded, sizeof bounded);
    memset(bounded.guard, 0x7e, sizeof bounded.guard);
    u_assert_int_eq(dogecoin_p2pkh_address_to_pubkey_hash(internal_p2pkh_address, bounded.script), 1);
    u_assert_str_eq(bounded.script, utxo_scriptpubkey);
    size_t g;
    for (g = 0; g < sizeof bounded.guard; g++) {
        u_assert_int_eq(bounded.guard[g], 0x7e);
    }

    /* getAddrFromPubkeyHash inverts dogecoin_address_to_pubkey_hash. */
    char* hash160 = dogecoin_address_to_pubkey_hash(internal_p2pkh_address);
    u_assert_int_eq((int)strlen(hash160), PUBKEYHASHLEN - 1);
    u_assert_true(getAddrFromPubkeyHash(hash160, isTestnetFromB58Prefix(internal_p2pkh_address), p2pkh_address));
    u_assert_str_eq(p2pkh_address, internal_p2pkh_address);

    /* Each rejects the other's input rather than returning a wrong address. */
    u_assert_int_eq(getAddrFromScriptPubKey(hash160, isTestnetFromB58Prefix(internal_p2pkh_address), p2pkh_address), 0);
    u_assert_int_eq(getAddrFromPubkeyHash(utxo_scriptpubkey, isTestnetFromB58Prefix(internal_p2pkh_address), p2pkh_address), 0);

    // ----------------------------------------------------------------
    // test conversion from private key (wif) to script hash
    res = dogecoin_private_key_wif_to_pubkey_hash(private_key_wif);

    u_assert_str_eq(res, utxo_scriptpubkey);
    dogecoin_free(res);

    // ----------------------------------------------------------------
    // test remove_all - *not noticeable unless running valgrind ./tests*
    // remove working transaction object from hashmap
    remove_all();

    // ----------------------------------------------------------------
    // test chainparams wrapper functions

    // Call isTestnetFromB58Prefix
    u_assert_true(isTestnetFromB58Prefix("nhUDhr7bUum2LE2JsuZqY4iy411CQoweuD"));

    // Call isMainnetFromB58Prefix
    u_assert_true(isMainnetFromB58Prefix("D6vSSr6ftnicfpSNARqezdehAL5Abe2LQw"));

    // ----------------------------------------------------------------
    // optional Falcon-512 OP_RETURN commit test (only when built with liboqs)
#ifdef USE_LIBOQS
    uint8_t *pk = NULL, *sk = NULL, *sig = NULL;
    size_t pk_len = 0, sk_len = 0, sig_len = 0;

    // generate keypair
    u_assert_true(dogecoin_falcon512_keypair(&pk, &pk_len, &sk, &sk_len));

    // sign a simple 32-byte message (for demo; a tx sighash could also be used)
    uint8_t msg[32];
    for (int i = 0; i < 32; ++i) msg[i] = (uint8_t)i;
    u_assert_true(dogecoin_falcon512_sign(sk, sk_len, msg, sizeof msg, &sig, &sig_len));

    // verify signature
    u_assert_true(dogecoin_falcon512_verify(pk, pk_len, msg, sizeof msg, sig, sig_len));

    // wrapper output lengths must match the algorithm's fixed sizes, and the
    // verifier must reject a tampered message, a tampered signature, and a
    // wrong-length public key. These guard against the wrapper silently
    // mangling lengths or skipping validation.
    u_assert_true(pk_len == 897 && sig_len > 0 && sig_len <= 752);
    {
        uint8_t bad_msg[32]; memcpy(bad_msg, msg, sizeof msg); bad_msg[0] ^= 0xff;
        u_assert_true(!dogecoin_falcon512_verify(pk, pk_len, bad_msg, sizeof bad_msg, sig, sig_len));
        uint8_t* bad_sig = malloc(sig_len); memcpy(bad_sig, sig, sig_len); bad_sig[sig_len/2] ^= 0xff;
        u_assert_true(!dogecoin_falcon512_verify(pk, pk_len, msg, sizeof msg, bad_sig, sig_len));
        free(bad_sig);
        u_assert_true(!dogecoin_falcon512_verify(pk, pk_len - 1, msg, sizeof msg, sig, sig_len));
    }

    // compute commit = SHA256(pk||sig)
    uint8_t commit32[32];
    u_assert_true(dogecoin_falcon512_commit_bytes(pk, pk_len, sig, sig_len, commit32));

    // build a tx and add OP_RETURN commit
    dogecoin_tx* txc = dogecoin_tx_new();
    u_assert_true(dogecoin_tx_add_falcon512_commit(txc, commit32));

    uint8_t extracted[32];
    u_assert_true(dogecoin_tx_extract_falcon512_commit(txc, extracted));
    u_assert_true(memcmp(extracted, commit32, 32) == 0);

    // cleanup
    dogecoin_tx_free(txc);
    dogecoin_free(pk);
    dogecoin_free(sk);
    dogecoin_free(sig);

    // optional Dilithium2 OP_RETURN commit test
    uint8_t *dpk = NULL, *dsk = NULL, *dsig = NULL;
    size_t dpk_len = 0, dsk_len = 0, dsig_len = 0;

    u_assert_true(dogecoin_dilithium2_keypair(&dpk, &dpk_len, &dsk, &dsk_len));
    u_assert_true(dogecoin_dilithium2_sign(dsk, dsk_len, msg, sizeof msg, &dsig, &dsig_len));
    u_assert_true(dogecoin_dilithium2_verify(dpk, dpk_len, msg, sizeof msg, dsig, dsig_len));

    {
        uint8_t* phase1_sig = NULL;
        size_t phase1_sig_len = 0;
        u_assert_true(dogecoin_mldsa44_phase1_sign(dsk, dsk_len, msg, sizeof(msg),
                                                   &phase1_sig, &phase1_sig_len));
        u_assert_true(dogecoin_mldsa44_phase1_verify(dpk, dpk_len, msg, sizeof(msg),
                                                     phase1_sig, phase1_sig_len));
        u_assert_true(!dogecoin_dilithium2_verify(dpk, dpk_len, msg, sizeof(msg),
                                                  phase1_sig, phase1_sig_len));
        u_assert_true(!dogecoin_mldsa44_phase1_verify(dpk, dpk_len, msg, sizeof(msg),
                                                      dsig, dsig_len));
        OQS_SIG* oqs = OQS_SIG_new("ML-DSA-44");
        const uint8_t phase1_context[] = "dogecoin-pqc-commitment-v1";
        const uint8_t opcode_context[] = "dogecoin-checksigpq-v1";
        u_assert_true(oqs != NULL);
        u_assert_true(OQS_SIG_verify_with_ctx_str(
            oqs, msg, sizeof(msg), phase1_sig, phase1_sig_len,
            phase1_context, sizeof(phase1_context) - 1, dpk) == OQS_SUCCESS);
        u_assert_true(OQS_SIG_verify_with_ctx_str(
            oqs, msg, sizeof(msg), phase1_sig, phase1_sig_len,
            opcode_context, sizeof(opcode_context) - 1, dpk) != OQS_SUCCESS);
        uint8_t* opcode_sig = dogecoin_malloc(oqs->length_signature);
        size_t opcode_sig_len = 0;
        u_assert_true(opcode_sig != NULL);
        u_assert_true(OQS_SIG_sign_with_ctx_str(
            oqs, opcode_sig, &opcode_sig_len, msg, sizeof(msg),
            opcode_context, sizeof(opcode_context) - 1, dsk) == OQS_SUCCESS);
        u_assert_true(!dogecoin_mldsa44_phase1_verify(dpk, dpk_len, msg, sizeof(msg),
                                                      opcode_sig, opcode_sig_len));
        dogecoin_free(opcode_sig);
        OQS_SIG_free(oqs);
        dogecoin_free(phase1_sig);
    }

    // wrapper length/negative checks (see Falcon block above for rationale)
    u_assert_true(dpk_len == 1312 && dsig_len > 0 && dsig_len <= 2420);
    {
        uint8_t bad_msg[32]; memcpy(bad_msg, msg, sizeof msg); bad_msg[0] ^= 0xff;
        u_assert_true(!dogecoin_dilithium2_verify(dpk, dpk_len, bad_msg, sizeof bad_msg, dsig, dsig_len));
        uint8_t* bad_sig = malloc(dsig_len); memcpy(bad_sig, dsig, dsig_len); bad_sig[dsig_len/2] ^= 0xff;
        u_assert_true(!dogecoin_dilithium2_verify(dpk, dpk_len, msg, sizeof msg, bad_sig, dsig_len));
        free(bad_sig);
        u_assert_true(!dogecoin_dilithium2_verify(dpk, dpk_len - 1, msg, sizeof msg, dsig, dsig_len));
    }

    uint8_t dcommit32[32];
    u_assert_true(dogecoin_dilithium2_commit_bytes(dpk, dpk_len, dsig, dsig_len, dcommit32));

    dogecoin_tx* dtxc = dogecoin_tx_new();
    u_assert_true(dogecoin_tx_add_dilithium2_commit(dtxc, dcommit32));

    uint8_t dextracted[32];
    u_assert_true(dogecoin_tx_extract_dilithium2_commit(dtxc, dextracted));
    u_assert_true(memcmp(dextracted, dcommit32, 32) == 0);

    dogecoin_tx_free(dtxc);
    dogecoin_free(dpk);
    dogecoin_free(dsk);
    dogecoin_free(dsig);

#ifdef USE_RACCOON_G
    // optional Raccoon-G-44 OP_RETURN commit + HD derivation test
    uint8_t *rpk = NULL, *rsk = NULL, *rsig = NULL;
    size_t rpk_len = 0, rsk_len = 0, rsig_len = 0;

    u_assert_true(dogecoin_raccoong44_keypair(&rpk, &rpk_len, &rsk, &rsk_len));
    u_assert_true(dogecoin_raccoong44_sign(rsk, rsk_len, msg, sizeof msg, &rsig, &rsig_len));
    u_assert_true(dogecoin_raccoong44_verify(rpk, rpk_len, msg, sizeof msg, rsig, rsig_len));

    uint8_t rcommit32[32];
    u_assert_true(dogecoin_raccoong44_commit_bytes(rpk, rpk_len, rsig, rsig_len, rcommit32));

    dogecoin_tx* rtxc = dogecoin_tx_new();
    u_assert_true(dogecoin_tx_add_raccoong44_commit(rtxc, rcommit32));

    uint8_t rextracted[32];
    u_assert_true(dogecoin_tx_extract_raccoong44_commit(rtxc, rextracted));
    u_assert_true(memcmp(rextracted, rcommit32, 32) == 0);

    uint8_t hd_chaincode[DOGECOIN_PQC_RACCOON_CHAINCODE_LEN];
    memset(hd_chaincode, 0x42, sizeof(hd_chaincode));
    uint8_t *child_sk = NULL, *child_pk = NULL;
    size_t child_sk_len = 0, child_pk_len = 0;
    u_assert_true(dogecoin_raccoong44_hd_derive_priv(rsk, rsk_len, rpk, rpk_len, hd_chaincode, 7, true, &child_sk, &child_sk_len, &child_pk, &child_pk_len));

    /* Sign with the derived child secret key and verify against the derived
       child public key. This is a critical regression test for the additive
       lattice HD scheme: derive_priv and derive_pub agreeing on pk_bytes is
       NOT sufficient — the matching (sk, pk) pair must also produce a sig
       that verifies. The previous (now-removed) implementation passed the
       pk-equality check while silently producing non-matching keys. */
    uint8_t *child_sig = NULL;
    size_t child_sig_len = 0;
    u_assert_true(dogecoin_raccoong44_sign(child_sk, child_sk_len, msg, sizeof msg, &child_sig, &child_sig_len));
    u_assert_true(dogecoin_raccoong44_verify(child_pk, child_pk_len, msg, sizeof msg, child_sig, child_sig_len));

    /* Key-isolation: signing with the PARENT secret must NOT verify against
       the CHILD public key, otherwise the derivation collapses domains. */
    uint8_t *parent_sig = NULL;
    size_t parent_sig_len = 0;
    u_assert_true(dogecoin_raccoong44_sign(rsk, rsk_len, msg, sizeof msg, &parent_sig, &parent_sig_len));
    u_assert_true(dogecoin_raccoong44_verify(child_pk, child_pk_len, msg, sizeof msg, parent_sig, parent_sig_len) == false);

    dogecoin_tx_free(rtxc);
    dogecoin_free(rpk);
    dogecoin_free(rsk);
    dogecoin_free(rsig);
    dogecoin_free(child_sk);
    dogecoin_free(child_pk);
    dogecoin_free(child_sig);
    dogecoin_free(parent_sig);
#endif /* USE_RACCOON_G */

    cstring* carrier_redeem = NULL;
    cstring* carrier_spk = NULL;
    u_assert_true(dogecoin_pqc_carrier_build_redeemscript(&carrier_redeem));
    u_assert_true(dogecoin_pqc_carrier_build_p2sh_scriptpubkey(carrier_redeem, &carrier_spk));

    const uint16_t test_pk_len = 48;
    const uint16_t test_sig_len = 96;
    size_t full_len = (size_t)test_pk_len + (size_t)test_sig_len;
    uint8_t* full = dogecoin_malloc(full_len);
    for (size_t i = 0; i < full_len; i++) full[i] = (uint8_t)(i & 0xff);
    cstring* carrier_ss = NULL;
    char tag8[DOGECOIN_PQC_CARRIER_TAG_LEN] = { 'F','L','C','1','F','U','L','L' };
    u_assert_true(dogecoin_pqc_carrier_build_part_scriptsig(
        tag8, 0, 1, test_pk_len, (uint16_t)full_len, full, full_len, carrier_redeem, &carrier_ss));

    char out_tag8[9];
    uint8_t part_index = 0, part_total = 0;
    uint16_t out_pk_len = 0, out_full_len = 0;
    uint8_t* out_part = NULL;
    size_t out_part_len = 0;
    cstring* out_redeem = NULL;
    u_assert_true(dogecoin_pqc_carrier_parse_part_scriptsig(
        carrier_ss, out_tag8, &part_index, &part_total, &out_pk_len, &out_full_len, &out_part, &out_part_len, &out_redeem));
    u_assert_true(part_index == 0 && part_total == 1);
    u_assert_true(out_pk_len == test_pk_len);
    u_assert_true(out_full_len == full_len);
    u_assert_true(out_part_len == full_len);
    u_assert_true(memcmp(out_part, full, full_len) == 0);
    u_assert_true(out_redeem->len == carrier_redeem->len);
    u_assert_true(memcmp(out_redeem->str, carrier_redeem->str, carrier_redeem->len) == 0);

    dogecoin_free(out_part);
    cstr_free(out_redeem, true);
    cstr_free(carrier_ss, true);
    dogecoin_free(full);
    cstr_free(carrier_spk, true);
    cstr_free(carrier_redeem, true);
#endif

#if defined(USE_LIBOQS) || defined(USE_RACCOON_G)
    {
        uint8_t chunks[3][445];
        uint8_t signature[73] = {0x30};
        signature[72] = SIGHASH_ALL;
        memset(chunks, 0x42, sizeof(chunks));
        dogecoin_pqc_carrier_v2_part part = {0}, parsed;
        memcpy(part.tag, "DIL2FULL", 8);
        part.part_total = 1;
        part.restore_index = 3;
        part.pk_len = 500;
        part.full_len = 1335;
        part.sender_pubkey[0] = 2;
        for (size_t i = 0; i < 3; ++i) {
            part.chunks[i] = chunks[i];
            part.chunk_len[i] = sizeof(chunks[i]);
        }
        part.signature = signature;
        part.signature_len = sizeof(signature);
        cstring *redeem = NULL, *ss = NULL;
        u_assert_true(dogecoin_pqc_carrier_v2_redeem(&part, &redeem));
        u_assert_true(redeem->len == 211);
        u_assert_true(dogecoin_pqc_carrier_v2_scriptsig(&part, &ss));
        u_assert_true(ss->len == 1649);
        u_assert_true(dogecoin_pqc_carrier_v2_parse(ss, &parsed));
        u_assert_true(parsed.restore_index == 3 && parsed.pk_len == 500 &&
                      parsed.full_len == 1335 && parsed.chunk_len[2] == 445);

        const size_t tamper_offsets[] = {1, 13, 21, 469, 917, 1648};
        for (size_t i = 0; i < sizeof(tamper_offsets) / sizeof(tamper_offsets[0]); ++i) {
            ss->str[tamper_offsets[i]] ^= 1;
            u_assert_true(!dogecoin_pqc_carrier_v2_parse(ss, &parsed));
            ss->str[tamper_offsets[i]] ^= 1;
        }
        signature[72] = SIGHASH_ALL | SIGHASH_ANYONECANPAY;
        cstring* rejected = NULL;
        u_assert_true(!dogecoin_pqc_carrier_v2_scriptsig(&part, &rejected));
        signature[72] = SIGHASH_ALL;
        cstr_free(ss, true);

        chunks[0][0] = 1;
        chunks[1][0] = 1;
        part.pk_len = 1;
        part.full_len = 446;
        part.chunk_len[0] = 445;
        part.chunk_len[1] = 1;
        part.chunk_len[2] = 0;
        u_assert_true(dogecoin_pqc_carrier_v2_scriptsig(&part, &ss));
        u_assert_true((uint8_t)ss->str[466] == OP_1);
        u_assert_true(dogecoin_pqc_carrier_v2_parse(ss, &parsed));
        u_assert_true(parsed.chunk_len[0] == 445 && parsed.chunk_len[1] == 1 &&
                      parsed.chunks[1][0] == 1 && parsed.chunk_len[2] == 0);
        cstr_free(ss, true);
        cstr_free(redeem, true);
    }
#endif

#ifdef USE_RACCOON_G
    {
        const char tag[8] = {'R', 'C', 'G', '4', 'F', 'U', 'L', 'L'};
        const uint8_t bytes[14] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
        cstring* redeem = NULL;
        dogecoin_tx* reveal = dogecoin_tx_new();
        u_assert_true(reveal != NULL);
        u_assert_true(dogecoin_pqc_carrier_build_redeemscript(&redeem));
        for (uint8_t i = 0; i < 2; i++) {
            cstring* scriptsig = NULL;
            dogecoin_tx_in* in = dogecoin_tx_in_new();
            u_assert_true(in != NULL);
            u_assert_true(dogecoin_pqc_carrier_build_part_scriptsig(
                tag, i, 2, 5, 10, bytes + i * 7, 7, redeem, &scriptsig));
            cstr_free(in->script_sig, true);
            in->script_sig = scriptsig;
            vector_add(reveal->vin, in);
        }
        dogecoin_pqc_algo_t algo;
        const uint8_t *pk_out, *sig_out;
        size_t pk_size, sig_size, vin, buf_size;
        uint8_t* buf = NULL;
        u_assert_true(dogecoin_pqc_carrier_extract_scriptsig(
            reveal, &algo, &pk_out, &pk_size, &sig_out, &sig_size, &vin, &buf, &buf_size));
        u_assert_true(buf_size == 10 && pk_size == 5 && sig_size == 5);
        u_assert_true(memcmp(buf, bytes, 10) == 0);
        dogecoin_free(buf);

        dogecoin_tx_in* second = vector_idx(reveal->vin, 1);
        cstr_free(second->script_sig, true);
        u_assert_true(dogecoin_pqc_carrier_build_part_scriptsig(
            tag, 1, 2, 6, 10, bytes + 7, 7, redeem, &second->script_sig));
        u_assert_true(!dogecoin_pqc_carrier_extract_scriptsig(
            reveal, &algo, &pk_out, &pk_size, &sig_out, &sig_size, &vin, &buf, &buf_size));

        cstr_free(second->script_sig, true);
        u_assert_true(dogecoin_pqc_carrier_build_part_scriptsig(
            tag, 0, 2, 5, 10, bytes + 7, 7, redeem, &second->script_sig));
        u_assert_true(!dogecoin_pqc_carrier_extract_scriptsig(
            reveal, &algo, &pk_out, &pk_size, &sig_out, &sig_size, &vin, &buf, &buf_size));

        cstr_free(second->script_sig, true);
        u_assert_true(dogecoin_pqc_carrier_build_part_scriptsig(
            tag, 1, 2, 5, 10, bytes + 7, 1, redeem, &second->script_sig));
        u_assert_true(!dogecoin_pqc_carrier_extract_scriptsig(
            reveal, &algo, &pk_out, &pk_size, &sig_out, &sig_size, &vin, &buf, &buf_size));
        dogecoin_tx_free(reveal);
        cstr_free(redeem, true);
    }
#endif
}

void test_transaction_ts_contexts() {
    dogecoin_transaction_context* ctx1 = dogecoin_transaction_context_new();
    dogecoin_transaction_context* ctx2 = dogecoin_transaction_context_new();
    u_assert_true(ctx1 != NULL);
    u_assert_true(ctx2 != NULL);

    int tx1 = start_transaction_ts(ctx1);
    int tx2 = start_transaction_ts(ctx2);
    u_assert_int_eq(tx1, 1);
    u_assert_int_eq(tx2, 1);

    working_transaction* wtx1 = find_transaction_ts(ctx1, tx1);
    working_transaction* wtx2 = find_transaction_ts(ctx2, tx2);
    u_assert_true(wtx1 != NULL);
    u_assert_true(wtx2 != NULL);

    u_assert_true(wtx1 != wtx2);

    /* remove then release: remove_transaction_ts unlinks the entry from the
       registry and marks pending_delete because refcount > 0; the paired
       release_transaction_ts drops the count to zero and completes the free. */
    remove_transaction_ts(ctx1, wtx1);
    release_transaction_ts(ctx1, wtx1);
    remove_transaction_ts(ctx2, wtx2);
    release_transaction_ts(ctx2, wtx2);
    dogecoin_transaction_context_free(ctx1);
    dogecoin_transaction_context_free(ctx2);
}

void test_transaction_ts_wrappers() {
    dogecoin_tx* tx = dogecoin_tx_new_ts();
    u_assert_not_null(tx);

    dogecoin_tx_in* tx_in = dogecoin_tx_in_new();
    u_assert_not_null(tx_in);
    dogecoin_hash_clear(tx_in->prevout.hash);
    tx_in->prevout.n = 0;
    tx_in->script_sig = cstr_new_sz(32);
    /* P2PKH script template used by legacy transaction test vectors. */
    uint8_t script_raw[25] = {
        0x76, 0xa9, 0x14, 0xd8, 0xc4, 0x3e, 0x6f, 0x68, 0xca, 0x4e,
        0xa1, 0xe9, 0xb9, 0x3d, 0xa2, 0xd1, 0xe3, 0xa9, 0x51, 0x18,
        0xfa, 0x4a, 0x7c, 0x88, 0xac
    };
    cstr_append_buf(tx_in->script_sig, script_raw, sizeof(script_raw));
    u_assert_int_eq(dogecoin_tx_add_input_ts(tx, tx_in), true);
    dogecoin_tx_in_free(tx_in);

    dogecoin_tx_out* tx_out = dogecoin_tx_out_new();
    u_assert_not_null(tx_out);
    tx_out->value = 1000;
    tx_out->script_pubkey = cstr_new_sz(1);
    cstr_append_c(tx_out->script_pubkey, OP_TRUE);
    u_assert_int_eq(dogecoin_tx_add_output_ts(tx, tx_out), true);
    dogecoin_tx_out_free(tx_out);

    dogecoin_ctx* ctx = dogecoin_ctx_new_ts(true, false);
    u_assert_not_null(ctx);
    dogecoin_wallet* wallet = dogecoin_wallet_load_ts(ctx, "tx_ts_wallet.db");
    u_assert_not_null(wallet);

    uint8_t seed[32];
    dogecoin_mem_zero(seed, sizeof(seed));
    seed[0] = 0x24;
    dogecoin_hdnode node;
    u_assert_true(dogecoin_hdnode_from_seed(seed, sizeof(seed), &node));
    dogecoin_wallet_set_master_key_copy(wallet, &node);

    int sign_rc = dogecoin_tx_sign_ts(tx, wallet, NULL);
    u_assert_int_eq(sign_rc, true);
    u_assert_int_eq(dogecoin_tx_finalize_ts(tx), true);

    dogecoin_wallet_free_ts(wallet);
    dogecoin_ctx_release(ctx);
    dogecoin_tx_free_ts(tx);
    remove("tx_ts_wallet.db");
}

#if !defined(_WIN32)
typedef struct tx_ts_stress_args_ {
    dogecoin_wallet* wallet;
    uint32_t id;
    dogecoin_bool ok;
} tx_ts_stress_args;

static void* tx_ts_stress_worker(void* user)
{
    tx_ts_stress_args* args = (tx_ts_stress_args*)user;
    args->ok = true;
    dogecoin_ecc_start();
    /* 4 iterations keeps the test fast under QEMU arm emulation */
    for (uint32_t i = 0; i < 4; i++) {
        dogecoin_tx* tx = dogecoin_tx_new_ts();
        if (!tx) {
            args->ok = false;
            break;
        }

        dogecoin_tx_in* tx_in = dogecoin_tx_in_new();
        dogecoin_hash_clear(tx_in->prevout.hash);
        tx_in->prevout.n = args->id * 1000 + i;
        tx_in->script_sig = cstr_new_sz(25);
        /* P2PKH script template reused from existing transaction test vectors. */
        uint8_t script_raw[25] = {
            0x76, 0xa9, 0x14, 0xd8, 0xc4, 0x3e, 0x6f, 0x68, 0xca, 0x4e,
            0xa1, 0xe9, 0xb9, 0x3d, 0xa2, 0xd1, 0xe3, 0xa9, 0x51, 0x18,
            0xfa, 0x4a, 0x7c, 0x88, 0xac
        };
        cstr_append_buf(tx_in->script_sig, script_raw, sizeof(script_raw));
        if (!dogecoin_tx_add_input_ts(tx, tx_in)) args->ok = false;
        dogecoin_tx_in_free(tx_in);

        dogecoin_tx_out* tx_out = dogecoin_tx_out_new();
        tx_out->value = 1000 + i;
        tx_out->script_pubkey = cstr_new_sz(1);
        cstr_append_c(tx_out->script_pubkey, OP_TRUE);
        if (!dogecoin_tx_add_output_ts(tx, tx_out)) args->ok = false;
        dogecoin_tx_out_free(tx_out);

        if (args->ok && !dogecoin_tx_sign_ts(tx, args->wallet, NULL)) args->ok = false;
        if (args->ok && !dogecoin_tx_finalize_ts(tx)) args->ok = false;
        dogecoin_tx_free_ts(tx);

        if (!args->ok) break;
    }
    dogecoin_ecc_stop();
    return NULL;
}

void test_transaction_ts_multithread_stress()
{
    dogecoin_ctx* ctx = dogecoin_ctx_new_ts(true, false);
    u_assert_not_null(ctx);
    dogecoin_wallet* wallet = dogecoin_wallet_load_ts(ctx, "tx_ts_wallet_stress.db");
    u_assert_not_null(wallet);

    uint8_t seed[32];
    dogecoin_mem_zero(seed, sizeof(seed));
    seed[0] = 0x39;
    dogecoin_hdnode node;
    u_assert_true(dogecoin_hdnode_from_seed(seed, sizeof(seed), &node));
    dogecoin_wallet_set_master_key_copy(wallet, &node);

    pthread_t threads[4];
    tx_ts_stress_args args[4];
    for (uint32_t i = 0; i < 4; i++) {
        args[i].wallet = wallet;
        args[i].id = i;
        args[i].ok = false;
        u_assert_int_eq(pthread_create(&threads[i], NULL, tx_ts_stress_worker, &args[i]), 0);
    }
    for (uint32_t i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
        u_assert_true(args[i].ok);
    }

    dogecoin_wallet_free_ts(wallet);
    dogecoin_ctx_release(ctx);
    remove("tx_ts_wallet_stress.db");
}
#endif/*
 * Large multi-input transaction (regression for finalize/sign on ~50 vin).
 * Run as its own test so armhf/QEMU does not retain test_transaction() stack.
 */
void test_transaction_large(void)
{
    const char* private_key_wif = "ci5prbqz7jXyFPVWKkHhPq4a9N8Dag3TpeRfuqqC2Nfr7gSqx1fy";
    const char* utxo_scriptpubkey = "76a914d8c43e6f68ca4ea1e9b93da2d1e3a95118fa4a7c88ac";
    const char* raw_hexadecimal_transaction;
    int working_transaction_index;

    working_transaction_index = start_transaction();

    // add inputs
    u_assert_int_eq(add_utxo(working_transaction_index, "00df9507524acbf5ccc1c00d152216c984192f1fc6edad81406b4371a7d91038", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "5d08f2928cefd155e377fe40a521cf66317bcde0a24c0d9094090306196dbbf8", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "9b9f872cbebff7d2242cbbde8d0fe7ca108be55bdde4a7e6905001f51bce2fc6", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "c9ef9105f0af21bef3df7affb68a8ccbf140b57bb3d880feafa98ff4a5ce7681", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "9e31e81fcb20f493affd2e3d4ec6cc7438021253b6e8869407479ed1b999ead3", 2), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "78314092f843b6b78347c87c7d43c1591586d56bfe6de800a10ed6ac600d330d", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "78cf3fc573cdd7b2226717ec697d5f9e813479194ba18aaf5ae715aa8a8d4427", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "a1cba23b31985476f25514b6593efd0fd0c625ceab071e90c3815521af385d4d", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "62fea417be4c37db98c220fe96f4753518d0422e6c6727d66162648c9c169bbd", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "d395def4e5590af657be7abc71549492e5d4f3679a60c758c20bf44c7daa5a51", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "55ea0e1b6612ae80e1b3f197dcf109e17d04bd9cd9853d4e826eac5cdd71b43a", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "9c58ce226db9e0595d49e1c1673d93a01f40afe92f6d588bc74b4a17decfe253", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "53a0bd6ea2d02d40323b6e1ea11357367a0d4632b2f8404632330e8c89c3ded6", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "d25dfc12e402124e7fe69488c9b330c6034ec7913d540b70c0539282d5000732", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "649b00be10ab02d6e884bb32946b682b03d2ed24d8c73a21a902d2c9f6731176", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "698f5b6e17a0c98266142276cfaf26776681275c9f7496a551ecfdb5dfad1960", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "15ffbba4111326cd0648c93c1b611d96a629e712e1ad849c9336bf3d99ec2767", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "27c6bd41f6146f5bfb690598e3c845603d9ada3b8ff468e8a4b4a9664b29c569", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "9ebd232f9e707ed0022a5367a519570f6df22b8e50eebc0a6874a5e4ab0ef3f2", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "d0af485f0930a91806916ee1ff815e0edf97aa4f9fda8bc6704e83dcfe00a0b4", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "da3b58e9113265ce41206181ccd7f76d1c333f702138c242e1255f6f04c4bd30", 4), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "7e026ee12f2f738242676d039222c887f6866818828567ec4a9a39ebf0e6e9a0", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "8d9c6d9be6bac379cbb05fa2fcaa37a364e3e2bd3186d5ca45f699656a0f3fbe", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "fbc24b8568e222e732e8a3573848b56a508880f4c27c67135ce9a5b814732e58", 8), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "66421a7d021930ac6ca4aa0b237736a7367a0ac5a86b62a7d1edc7a624786d2f", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "bbd247c762ecf4da6d010278afe1416efbc966af7a0d84a398d18fdd81defeb4", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "c648456de8b63927111afec155757962ee13dc569b1b441e2cd49766f27a0a11", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "f5cc0ffc8f39e6f654bf0de0c9e9d163fc49b0b57f3fc654d989bbfd99b34e09", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "d63e2e43e12fbb7d9478670e31ee66b3a4952d20e970b93cc1e3a534b7146b5d", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "a8cabbf23f3262679728c4de3774be1ee81b730fd4736b4b9c652841729b0fce", 4), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "7952236e62d381ea8f929e002d3195c202832be7017d9de69de262b03f5a97c5", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "8413920ef9835a24d2bb12c0e2d4354b432c863ad9a9a08ff5dd2762524e8f88", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "cd3dfdbd6eb1ea4dcaa1523ac50511ed8ed085595669fa9bfebe5706c95b9560", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "717010ccb3c7e2ca8114609c5a580901a1bfcaf63d56932f0f4417eacf6d6cdc", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "662368f336ecbb37758b886f431720219c3134ab00a9a4a3a3e400d8375923ba", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "5ab35e2e591de678b10df0d5ea5b64fde69351a35e0acc3597579c1966b091cc", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "7c3e156ac8abd2ba40a6123c5ca0cd06619a7bfcd19b58623a71dfde204c2eab", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "cd30ca40690d047446538a9da5336ac59b210739f99d0b3cd197f0a06cc709ea", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "ea05d48e2166cebc99b07769ee593396554f6e7fa8e82edef653d35b8e1c63c8", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "a4ac7e4a0320aae3545e73edc40871c8a103f27e93090553fd81b3d836c0f7d1", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "34e0f4b1762e258abaefe6a56d7060d6070e7ac8d229256e3890772b988c318d", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "872a896cae8669f0578f48ae5a8876923c957f35df3a5a96a4e3372498670105", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "e53023539c1be3112baba7a5ae55d5feebdd93f7131170d09346c09a46f45fc4", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "91e640201d2762b8ddd6dac653a87267c52ef2341809fa4f7b5340323a115aee", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "9a390760c8f4ed07eaf8ac75ccededd6d17784951c41579bec1a13492b300a6d", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "b2218023c6c9e6c41e017dfe63975acf95dd739a3a3ead13e58e6e9ab6bad28e", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "f9fb2f91935120241c59efb8c1d0d0f2994753520defbbde3e4c623c1d8f75d3", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "183c428655c9988cdf54613265ccbf8e0e082ae4534ce5f352e5fa9500974993", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "53484bf1dba5cd4d14512129af2c8088a2700e2d2c73431f121cb5971170b5db", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "b7674978eda56ee91f5003ae6ffbcda169cb016913c99562b32bc6ef91753998", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "21db9e7e6e2b72a972ad4a7e511ca7d3bce5f6bc043dbb05b8c03f8b4a97df37", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "c338e6dd38b40fe144c25a5c6d14c44f40611d3569e874beda608dc01ae658dd", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "b9638873605d5f4a8a1e5eea4a87ece8e6525c51816ca70d8dd8f650f359c19b", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "20875c96439f6248ed393da0b67cc62ef4bd463a0c42ced465e3c51caceee060", 0), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "5be3badc9048ffc367fc8ca485a5523b0741f8748229ad560f31f6a1f1f9705e", 1), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "ed14fd5e700619b7a64413a61cbccba4861dfe30688a7cdedb322f7e562a37ef", 1), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "4ddfffea5375a08774981c0e5fec8ffab4cc4912c0d1dc5470efb35b1f0c1be6", 1), 1);
    u_assert_int_eq(add_utxo(working_transaction_index, "ab2a5bad51b793715304ffa208ca9127d20a1f1fe7892c58cdbb6c8f2b6fc5e2", 0), 1);

    // add outputs
    u_assert_int_eq(add_output(working_transaction_index, "DGKhMhaagCrpQuzuKQoZsGYnCsw8f2DuBq", "97687.14577424"), 1);

    // finalize the transaction and verify its not null or empty
    raw_hexadecimal_transaction = finalize_transaction(working_transaction_index, "DGKhMhaagCrpQuzuKQoZsGYnCsw8f2DuBq", "0.08679272", "97687.23256696", "DMVMYSajAj7qQ7L6D81KiGxTMx8mrB9cgc");
    u_assert_not_null(raw_hexadecimal_transaction);
    u_assert_str_not_eq(raw_hexadecimal_transaction, "");

    /* Large-tx signing buffers must be heap-allocated (armhf/QEMU stack is ~8 MiB). */
    char* txhex_large = (char*)calloc(1, TXHEXMAXLEN + 1);
    char* tx_work_buf = (char*)calloc(1, TXHEXMAXLEN + 1);
    u_assert_not_null(txhex_large);
    u_assert_not_null(tx_work_buf);

    // test finalize_transaction_ex on the large transaction
    u_assert_true(finalize_transaction_ex(working_transaction_index, "DGKhMhaagCrpQuzuKQoZsGYnCsw8f2DuBq", "0.08679272", "97687.23256696", "DMVMYSajAj7qQ7L6D81KiGxTMx8mrB9cgc", txhex_large, TXHEXMAXLEN + 1) > 0);
    u_assert_str_not_eq(txhex_large, "");

    // get_raw_transaction_ex must produce identical hex
    int len2 = get_raw_transaction_ex(working_transaction_index, tx_work_buf, TXHEXMAXLEN + 1);
    u_assert_true(len2 > 0);
    u_assert_str_eq(tx_work_buf, txhex_large);

    // test sign_raw_transaction_ex on input 0 of the large transaction
    size_t need2 = 0;
    u_assert_int_eq(sign_raw_transaction_ex(0, txhex_large, NULL, &need2, utxo_scriptpubkey, 1, private_key_wif), 1);

    char* out2 = malloc(need2);
    u_assert_not_null(out2);
    u_assert_int_eq(sign_raw_transaction_ex(0, txhex_large, out2, &need2, utxo_scriptpubkey, 1, private_key_wif), 1);
    u_assert_true(strlen(out2) > 0);
    free(out2);

    // sign just vin-0 and store it
    u_assert_true(sign_indexed_raw_transaction_ex(working_transaction_index, 0, utxo_scriptpubkey, 1, private_key_wif, tx_work_buf, TXHEXMAXLEN + 1));
    u_assert_str_eq(tx_work_buf, get_raw_transaction(working_transaction_index));

    // sign all remaining inputs in one shot
    u_assert_true(sign_transaction_ex(working_transaction_index, utxo_scriptpubkey, private_key_wif, tx_work_buf, TXHEXMAXLEN + 1));
    u_assert_str_eq(tx_work_buf, get_raw_transaction(working_transaction_index));

    // convenience wrapper that does the same with just the priv-key
    u_assert_true(sign_transaction_w_privkey_ex(working_transaction_index, private_key_wif, tx_work_buf, TXHEXMAXLEN + 1));
    u_assert_str_eq(tx_work_buf, get_raw_transaction(working_transaction_index));

    free(txhex_large);
    free(tx_work_buf);
}