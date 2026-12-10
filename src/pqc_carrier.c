/*

 The MIT License (MIT)

 Copyright (c) 2026 edtubbs
 Copyright (c) 2026 The Dogecoin Foundation

 Permission is hereby granted, free of charge, to any person obtaining
 a copy of this software and associated documentation files (the "Software"),
 to deal in the Software without restriction, including without limitation
 the rights to use, copy, modify, merge, publish, distribute, sublicense,
 and/or sell copies of the Software, and to permit persons to whom the
 Software is furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included
 in all copies or substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
 OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 OTHER DEALINGS IN THE SOFTWARE.

*/

/*
 * PQC P2SH carrier transaction construction and parsing.
 *
 * Implements the P2SH carrier mode for post-quantum signature commitment
 * transactions.  TX_C creates P2SH outputs whose redeem script is simply
 * OP_DROP*5 OP_1.  TX_R spends those outputs, embedding the full PQ
 * public key and signature in the scriptSig as tagged, chunked data
 * pushes that miners accept (non-standard but consensus-valid).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <dogecoin/mem.h>
#include <dogecoin/ecc.h>
#include <dogecoin/pqc_carrier.h>
#include <dogecoin/rmd160.h>
#include <dogecoin/script.h>
#include <dogecoin/sha2.h>
#include <dogecoin/tx.h>
#include <dogecoin/utils.h>
#ifdef USE_LIBOQS
#include <dogecoin/pqc_falcon.h>
#include <dogecoin/pqc_dilithium.h>
#endif
#ifdef USE_RACCOON_G
#include <dogecoin/pqc_raccoon.h>
#endif

/**
 * @brief This function pushes a single opcode byte onto a
 * script buffer.
 *
 * @param s The script buffer to append to.
 * @param op The opcode byte.
 *
 * @return Nothing.
 */
static void script_push_op(cstring* s, uint8_t op)
{
    cstr_append_buf(s, &op, 1);
}

/**
 * @brief This function pushes arbitrary data onto a script
 * buffer using the smallest canonical push encoding
 * (direct / OP_PUSHDATA1 / OP_PUSHDATA2).
 *
 * @param s The script buffer to append to.
 * @param data The pointer to the data bytes.
 * @param len The length of the data.
 *
 * @return Nothing.
 */
static void script_push_data(cstring* s, const uint8_t* data, size_t len)
{
    if (len == 0) {
        script_push_op(s, 0x00); /* OP_0 */
        return;
    }
    if (len <= 75) {
        uint8_t l = (uint8_t)len;
        cstr_append_buf(s, &l, 1);
        cstr_append_buf(s, data, len);
        return;
    }
    if (len <= 255) {
        uint8_t op = 0x4c; /* OP_PUSHDATA1 */
        uint8_t l = (uint8_t)len;
        cstr_append_buf(s, &op, 1);
        cstr_append_buf(s, &l, 1);
        cstr_append_buf(s, data, len);
        return;
    }
    uint8_t op = 0x4d; /* OP_PUSHDATA2 */
    uint16_t l = (uint16_t)len;
    uint8_t le[2] = { (uint8_t)(l & 0xff), (uint8_t)((l >> 8) & 0xff) };
    cstr_append_buf(s, &op, 1);
    cstr_append_buf(s, le, 2);
    cstr_append_buf(s, data, len);
}

/**
 * @brief This function reads one push-data element from raw
 * script bytes starting at *off.  On success, *out points
 * into the original buffer and *outlen is set.
 *
 * @param s The pointer to the raw script bytes.
 * @param slen The length of the script.
 * @param off The pointer to the current offset (updated on success).
 * @param out The pointer to receive the data pointer.
 * @param outlen The pointer to receive the data length.
 *
 * @return true on success, false on truncation or unexpected opcodes.
 */
static dogecoin_bool read_push(const uint8_t* s, size_t slen, size_t* off, const uint8_t** out, size_t* outlen)
{
    if (!s || !off || !out || !outlen || *off >= slen) return false;

    uint8_t op = s[*off];
    (*off)++;
    if (op == 0x00) {
        *out = NULL;
        *outlen = 0;
        return true;
    }
    if (op <= 75) {
        size_t n = op;
        if (*off + n > slen) return false;
        *out = s + *off;
        *outlen = n;
        *off += n;
        return true;
    }
    if (op == 0x4c) { /* OP_PUSHDATA1 */
        if (*off + 1 > slen) return false;
        size_t n = s[*off];
        *off += 1;
        if (*off + n > slen) return false;
        *out = s + *off;
        *outlen = n;
        *off += n;
        return true;
    }
    if (op == 0x4d) { /* OP_PUSHDATA2 */
        if (*off + 2 > slen) return false;
        size_t n = (size_t)s[*off] | ((size_t)s[*off + 1] << 8);
        *off += 2;
        if (*off + n > slen) return false;
        *out = s + *off;
        *outlen = n;
        *off += n;
        return true;
    }
    return false;
}

/**
 * @brief This function computes HASH160 (SHA-256 then
 * RIPEMD-160) of the given data.
 *
 * @param data The pointer to the input data.
 * @param len The length of the input data.
 * @param out20 The output buffer for the 20-byte hash.
 *
 * @return Nothing.
 */
static void hash160(const uint8_t* data, size_t len, uint8_t out20[20])
{
    uint8_t h32[32];
    sha256_raw(data, len, h32);
    rmd160(h32, sizeof(h32), out20);
}

static dogecoin_bool v2_part_valid(const dogecoin_pqc_carrier_v2_part* p)
{
    if (!p || (memcmp(p->tag, "FLC1FULL", 8) &&
               memcmp(p->tag, "DIL2FULL", 8) &&
               memcmp(p->tag, "RCG4FULL", 8)) ||
        !p->part_total || p->part_index >= p->part_total ||
        !p->pk_len || p->pk_len >= p->full_len ||
        (p->sender_pubkey[0] != 2 && p->sender_pubkey[0] != 3))
        return false;
    for (size_t i = 0; i < 3; ++i)
        if (p->chunk_len[i] > DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX ||
            (p->chunk_len[i] && !p->chunks[i]))
            return false;
    return true;
}

static dogecoin_bool v2_part_canonical(const dogecoin_pqc_carrier_v2_part* p)
{
    const size_t chunk_max = DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
    const size_t capacity = DOGECOIN_PQC_CARRIER_MAX_CHUNKS * chunk_max;
    if (!v2_part_valid(p) || p->part_total != (p->full_len + capacity - 1) / capacity)
        return false;
    size_t remaining = p->full_len - (size_t)p->part_index * capacity;
    for (size_t i = 0; i < DOGECOIN_PQC_CARRIER_MAX_CHUNKS; ++i) {
        size_t expected = remaining < chunk_max ? remaining : chunk_max;
        if (p->chunk_len[i] != expected) return false;
        remaining -= expected;
    }
    return true;
}

static void v2_header(const dogecoin_pqc_carrier_v2_part* p, uint8_t hdr[8])
{
    hdr[0] = 2;
    hdr[1] = p->part_index;
    hdr[2] = p->part_total;
    hdr[3] = p->restore_index;
    hdr[4] = p->pk_len >> 8;
    hdr[5] = p->pk_len;
    hdr[6] = p->full_len >> 8;
    hdr[7] = p->full_len;
}

dogecoin_bool dogecoin_pqc_carrier_v2_redeem(
    const dogecoin_pqc_carrier_v2_part* p, cstring** out_redeem)
{
    if (!out_redeem || !v2_part_valid(p)) return false;
    uint8_t hdr[8], script[DOGECOIN_PQC_CARRIER_V2_REDEEM_LEN];
    v2_header(p, hdr);
    size_t off = 0;
    script[off++] = 33;
    memcpy(script + off, p->sender_pubkey, 33);
    off += 33;
    script[off++] = OP_CHECKSIGVERIFY;
    const uint8_t* data[5] = {p->chunks[2], p->chunks[1], p->chunks[0], hdr, p->tag};
    size_t lengths[5] = {p->chunk_len[2], p->chunk_len[1], p->chunk_len[0], 8, 8};
    for (size_t i = 0; i < 5; ++i) {
        script[off++] = OP_SHA256;
        script[off++] = 32;
        sha256_raw(data[i], lengths[i], script + off);
        off += 32;
        script[off++] = OP_EQUALVERIFY;
    }
    script[off++] = OP_TRUE;
    *out_redeem = cstr_new_buf(script, off);
    return *out_redeem != NULL;
}

static dogecoin_bool v2_push(cstring* s, const uint8_t* p, size_t n)
{
    uint8_t prefix[3];
    size_t plen = 1;
    if (!n) prefix[0] = OP_0;
    else if (n == 1 && p[0] >= 1 && p[0] <= 16) prefix[0] = OP_1 + p[0] - 1;
    else if (n == 1 && p[0] == 0x81) prefix[0] = OP_1NEGATE;
    else if (n <= 75) prefix[0] = n;
    else if (n <= 255) {
        prefix[0] = OP_PUSHDATA1;
        prefix[1] = n;
        plen = 2;
    } else {
        prefix[0] = OP_PUSHDATA2;
        prefix[1] = n & 0xff;
        prefix[2] = n >> 8;
        plen = 3;
    }
    if (!cstr_append_buf(s, prefix, plen)) return false;
    if (!n || (n == 1 && ((p[0] >= 1 && p[0] <= 16) || p[0] == 0x81)))
        return true;
    return cstr_append_buf(s, p, n) != 0;
}

dogecoin_bool dogecoin_pqc_carrier_v2_scriptsig(
    const dogecoin_pqc_carrier_v2_part* p, cstring** out_scriptsig)
{
    if (!out_scriptsig || !v2_part_canonical(p) || !p->signature ||
        p->signature_len < DOGECOIN_PQC_MIN_DER_SIG_PUSH_LEN ||
        p->signature_len > DOGECOIN_PQC_MAX_DER_SIG_PUSH_LEN ||
        p->signature[p->signature_len - 1] != SIGHASH_ALL)
        return false;
    cstring* redeem = NULL;
    if (!dogecoin_pqc_carrier_v2_redeem(p, &redeem)) return false;
    cstring* ss = cstr_new_sz(1649);
    if (!ss) {
        cstr_free(redeem, true);
        return false;
    }
    uint8_t hdr[8];
    v2_header(p, hdr);
    dogecoin_bool ok = v2_push(ss, p->tag, 8) && v2_push(ss, hdr, 8);
    for (size_t i = 0; ok && i < 3; ++i)
        ok = v2_push(ss, p->chunks[i], p->chunk_len[i]);
    ok = ok && v2_push(ss, p->signature, p->signature_len) &&
         v2_push(ss, (const uint8_t*)redeem->str, redeem->len) && ss->len <= 1650;
    cstr_free(redeem, true);
    if (!ok) {
        cstr_free(ss, true);
        return false;
    }
    *out_scriptsig = ss;
    return true;
}

static dogecoin_bool v2_read_push(const uint8_t* s, size_t len, size_t* off,
                                  const uint8_t** out, size_t* outlen)
{
    static const uint8_t small[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x81};
    if (*off >= len) return false;
    uint8_t op = s[*off];
    if (op >= OP_1 && op <= OP_16) {
        ++*off;
        *out = &small[op - OP_1];
        *outlen = 1;
        return true;
    }
    if (op == OP_1NEGATE) {
        ++*off;
        *out = &small[16];
        *outlen = 1;
        return true;
    }
    if (!read_push(s, len, off, out, outlen)) return false;
    if ((op == OP_PUSHDATA1 && *outlen < 76) ||
        (op == OP_PUSHDATA2 && *outlen <= 255) ||
        (*outlen == 1 && ((*out)[0] == 0x81 || ((*out)[0] >= 1 && (*out)[0] <= 16))))
        return false;
    return true;
}

dogecoin_bool dogecoin_pqc_carrier_v2_parse(
    const cstring* ss, dogecoin_pqc_carrier_v2_part* out)
{
    if (!ss || !out || ss->len > 1650) return false;
    const uint8_t* s = (const uint8_t*)ss->str;
    const uint8_t* p;
    size_t off = 0, n;
    dogecoin_pqc_carrier_v2_part part = {0};
    if (!v2_read_push(s, ss->len, &off, &p, &n) || n != 8) return false;
    memcpy(part.tag, p, 8);
    if (!v2_read_push(s, ss->len, &off, &p, &n) || n != 8 || p[0] != 2) return false;
    part.part_index = p[1]; part.part_total = p[2]; part.restore_index = p[3];
    part.pk_len = ((uint16_t)p[4] << 8) | p[5];
    part.full_len = ((uint16_t)p[6] << 8) | p[7];
    for (size_t i = 0; i < 3; ++i)
        if (!v2_read_push(s, ss->len, &off, &part.chunks[i], &part.chunk_len[i]))
            return false;
    if (!v2_read_push(s, ss->len, &off, &part.signature, &part.signature_len) ||
        part.signature_len < DOGECOIN_PQC_MIN_DER_SIG_PUSH_LEN ||
        part.signature_len > DOGECOIN_PQC_MAX_DER_SIG_PUSH_LEN ||
        part.signature[part.signature_len - 1] != SIGHASH_ALL ||
        !v2_read_push(s, ss->len, &off, &p, &n) ||
        n != DOGECOIN_PQC_CARRIER_V2_REDEEM_LEN || off != ss->len || p[0] != 33)
        return false;
    memcpy(part.sender_pubkey, p + 1, 33);
    cstring* expected = NULL;
    if (!v2_part_canonical(&part) ||
        !dogecoin_pqc_carrier_v2_redeem(&part, &expected)) return false;
    dogecoin_bool ok = memcmp(p, expected->str, n) == 0;
    cstr_free(expected, true);
    if (!ok) return false;
    *out = part;
    return true;
}

static dogecoin_bool v2_pq_verify(const uint8_t tag[4],
                                  const uint8_t* pk, size_t pk_len,
                                  const uint8_t* msg, size_t msg_len,
                                  const uint8_t* sig, size_t sig_len)
{
#ifdef USE_LIBOQS
    if (!memcmp(tag, "FLC1", 4))
        return dogecoin_falcon512_verify(pk, pk_len, msg, msg_len, sig, sig_len);
    if (!memcmp(tag, "DIL2", 4))
        return dogecoin_mldsa44_phase1_verify(pk, pk_len, msg, msg_len, sig, sig_len);
#endif
#ifdef USE_RACCOON_G
    if (!memcmp(tag, "RCG4", 4))
        return dogecoin_raccoong44_verify(pk, pk_len, msg, msg_len, sig, sig_len);
#endif
    (void)tag; (void)pk; (void)pk_len; (void)msg; (void)msg_len;
    (void)sig; (void)sig_len;
    return false;
}

dogecoin_bool dogecoin_pqc_carrier_v2_extract(
    const dogecoin_tx* txr, uint8_t out_tag4[4],
    uint8_t** out_pk, size_t* out_pk_len,
    uint8_t** out_sig, size_t* out_sig_len,
    uint8_t out_commitment[32])
{
    if (!txr || !txr->vin || !out_tag4 || !out_pk || !out_pk_len ||
        !out_sig || !out_sig_len || !out_commitment)
        return false;
    *out_pk = NULL; *out_sig = NULL;
    *out_pk_len = 0; *out_sig_len = 0;
    dogecoin_pqc_carrier_v2_part parts[255];
    dogecoin_bool seen[255] = {0};
    uint8_t tag8[8] = {0}, total = 0;
    uint16_t pk_len = 0, full_len = 0;
    size_t found = 0;
    for (size_t i = 0; i < txr->vin->len; ++i) {
        const dogecoin_tx_in* in = vector_idx(txr->vin, i);
        dogecoin_pqc_carrier_v2_part part;
        if (!in || !dogecoin_pqc_carrier_v2_parse(in->script_sig, &part))
            continue;
        if (!found) {
            memcpy(tag8, part.tag, 8);
            total = part.part_total; pk_len = part.pk_len; full_len = part.full_len;
        }
        if (memcmp(tag8, part.tag, 8) || part.part_total != total ||
            part.pk_len != pk_len || part.full_len != full_len ||
            part.part_index >= total || seen[part.part_index])
            return false;
        seen[part.part_index] = true;
        parts[part.part_index] = part;
        ++found;
    }
    if (!found || found != total || !total || !pk_len || pk_len >= full_len)
        return false;
    size_t capacity = (size_t)total * 3 * DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
    uint8_t* full = dogecoin_malloc(full_len);
    if (!full) return false;
    size_t written = 0;
    for (size_t i = 0; i < total; ++i) {
        for (size_t j = 0; j < 3; ++j) {
            size_t n = parts[i].chunk_len[j];
            if (n) memcpy(full + written, parts[i].chunks[j], n);
            written += n;
        }
    }
    dogecoin_bool ok = written == full_len && full_len <= capacity;
    if (!ok) {
        dogecoin_free(full);
        return false;
    }
    uint8_t* pk = dogecoin_malloc(pk_len);
    uint8_t* sig = dogecoin_malloc(full_len - pk_len);
    if (!pk || !sig) {
        if (pk) dogecoin_free(pk);
        if (sig) dogecoin_free(sig);
        dogecoin_free(full);
        return false;
    }
    memcpy(pk, full, pk_len);
    memcpy(sig, full + pk_len, full_len - pk_len);
    sha256_raw(full, full_len, out_commitment);
    memcpy(out_tag4, tag8, 4);
    *out_pk = pk; *out_pk_len = pk_len;
    *out_sig = sig; *out_sig_len = full_len - pk_len;
    dogecoin_free(full);
    return true;
}

static dogecoin_tx* v2_clone_tx(const dogecoin_tx* source)
{
    if (!source) return NULL;
    dogecoin_tx* copy = dogecoin_tx_new();
    if (!copy) return NULL;
    dogecoin_tx_copy(copy, source);
    for (size_t i = 0; i < copy->vin->len; ++i) {
        dogecoin_tx_in* in = vector_idx(copy->vin, i);
        if (!in->script_sig) in->script_sig = cstr_new_sz(0);
        if (!in->script_sig) {
            dogecoin_tx_free(copy);
            return NULL;
        }
    }
    return copy;
}

dogecoin_bool dogecoin_pqc_carrier_v2_build_commit_tx(
    const dogecoin_tx* base, const cstring* prev_script,
    const uint8_t tag4[4], uint8_t restore_index, uint64_t carrier_value,
    const dogecoin_pubkey* sender_pubkey,
    const uint8_t* pk, size_t pk_len, const uint8_t* sig, size_t sig_len,
    dogecoin_tx** out_txc)
{
    if (!base || !base->vin || !base->vin->len || !base->vout || !base->vout->len ||
        !prev_script || !tag4 || !sender_pubkey || !sender_pubkey->compressed ||
        !pk || !sig || !out_txc || restore_index >= base->vout->len ||
        restore_index >= 255 || carrier_value > INT64_MAX)
        return false;
    *out_txc = NULL;
    if ((memcmp(tag4, "FLC1", 4) && memcmp(tag4, "DIL2", 4) && memcmp(tag4, "RCG4", 4)) ||
        !dogecoin_ecc_verify_pubkey(sender_pubkey->pubkey, true))
        return false;
    const uint8_t* p2pkh = (const uint8_t*)prev_script->str;
    if (prev_script->len != 25 || p2pkh[0] != OP_DUP || p2pkh[1] != OP_HASH160 ||
        p2pkh[2] != 20 || p2pkh[23] != OP_EQUALVERIFY || p2pkh[24] != OP_CHECKSIG)
        return false;
    uint8_t sender_hash[20];
    hash160(sender_pubkey->pubkey, 33, sender_hash);
    if (memcmp(sender_hash, p2pkh + 3, 20)) return false;
    for (size_t i = 0; i < base->vout->len; ++i) {
        const dogecoin_tx_out* out = vector_idx(base->vout, i);
        if (!out || !out->script_pubkey) return false;
        const uint8_t* script = (const uint8_t*)out->script_pubkey->str;
        if (out->script_pubkey->len == 38 && script[0] == OP_RETURN &&
            script[1] == 36 && (!memcmp(script + 2, "FLC1", 4) ||
                                !memcmp(script + 2, "DIL2", 4) ||
                                !memcmp(script + 2, "RCG4", 4)))
            return false;
    }
    dogecoin_tx* sighash_tx = v2_clone_tx(base);
    if (!sighash_tx) return false;
    uint8_t sighash[32];
    dogecoin_bool hash_ok = dogecoin_tx_sighash32(
        sighash_tx, prev_script, 0, SIGHASH_ALL, sighash);
    dogecoin_tx_free(sighash_tx);
    if (!hash_ok ||
        !v2_pq_verify(tag4, pk, pk_len, sighash, sizeof(sighash), sig, sig_len))
        return false;
    if (!pk_len || !sig_len || pk_len > UINT16_MAX || sig_len > UINT16_MAX ||
        pk_len > UINT16_MAX - sig_len)
        return false;
    size_t full_len = pk_len + sig_len;
    size_t count = (full_len + (3 * DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX) - 1) /
                   (3 * DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX);
    if (!count || count > 255 || carrier_value && count > (size_t)(INT64_MAX / carrier_value))
        return false;
    uint64_t total_value = count * carrier_value;
    dogecoin_tx_out* restore = vector_idx(base->vout, restore_index);
    if (!restore || restore->value < 0 || (uint64_t)restore->value < total_value)
        return false;

    dogecoin_tx* txc = v2_clone_tx(base);
    if (!txc) return false;
    restore = vector_idx(txc->vout, restore_index);
    restore->value -= (int64_t)total_value;
    uint8_t commit[32], commit_script[38];
    sha256_context ctx;
    sha256_init(&ctx); sha256_write(&ctx, pk, pk_len); sha256_write(&ctx, sig, sig_len);
    sha256_finalize(&ctx, commit);
    commit_script[0] = OP_RETURN; commit_script[1] = 36;
    memcpy(commit_script + 2, tag4, 4); memcpy(commit_script + 6, commit, 32);
    dogecoin_tx_out* commit_out = dogecoin_tx_out_new();
    if (!commit_out) { dogecoin_tx_free(txc); return false; }
    commit_out->value = 0;
    commit_out->script_pubkey = cstr_new_buf(commit_script, sizeof(commit_script));
    if (!commit_out->script_pubkey || !vector_add(txc->vout, commit_out)) {
        dogecoin_tx_out_free(commit_out); dogecoin_tx_free(txc); return false;
    }
    uint8_t tag8[8]; memcpy(tag8, tag4, 4); memcpy(tag8 + 4, "FULL", 4);
    const uint8_t* full = NULL;
    uint8_t* payload = dogecoin_malloc(full_len);
    if (!payload) { dogecoin_tx_free(txc); return false; }
    memcpy(payload, pk, pk_len); memcpy(payload + pk_len, sig, sig_len);
    full = payload;
    dogecoin_bool ok = true;
    for (size_t i = 0; ok && i < count; ++i) {
        dogecoin_pqc_carrier_v2_part part = {0};
        memcpy(part.tag, tag8, 8);
        part.part_index = i; part.part_total = count; part.restore_index = restore_index;
        part.pk_len = pk_len; part.full_len = full_len;
        memcpy(part.sender_pubkey, sender_pubkey->pubkey, 33);
        size_t pos = i * 3 * DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
        for (size_t j = 0; j < 3; ++j) {
            size_t n = full_len - pos;
            if (n > DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX) n = DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
            part.chunks[j] = full + pos; part.chunk_len[j] = n; pos += n;
        }
        cstring *redeem = NULL, *spk = NULL;
        ok = dogecoin_pqc_carrier_v2_redeem(&part, &redeem) &&
             dogecoin_pqc_carrier_build_p2sh_scriptpubkey(redeem, &spk);
        dogecoin_tx_out* out = ok ? dogecoin_tx_out_new() : NULL;
        if (ok && out) {
            out->value = (int64_t)carrier_value;
            out->script_pubkey = cstr_new_buf(spk->str, spk->len);
            ok = out->script_pubkey && vector_add(txc->vout, out);
        } else ok = false;
        if (!ok && out) dogecoin_tx_out_free(out);
        if (spk) cstr_free(spk, true);
        if (redeem) cstr_free(redeem, true);
    }
    dogecoin_free(payload);
    if (!ok) { dogecoin_tx_free(txc); return false; }
    *out_txc = txc;
    return true;
}

dogecoin_bool dogecoin_pqc_carrier_v2_build_reveal_tx(
    const dogecoin_tx* txc, const dogecoin_tx* txr_template,
    const cstring* prev_script, const uint8_t tag4[4], uint8_t restore_index,
    const dogecoin_key* sender_key, const uint8_t* pk, size_t pk_len,
    const uint8_t* sig, size_t sig_len, dogecoin_tx** out_txr)
{
    if (!txc || !txr_template || !txr_template->vin || !prev_script ||
        !tag4 || !sender_key || !pk || !sig || !out_txr ||
        !dogecoin_privkey_is_valid(sender_key))
        return false;
    *out_txr = NULL;
    uint8_t commit[32], commit_script[38], tag8[8];
    sha256_context ctx;
    sha256_init(&ctx); sha256_write(&ctx, pk, pk_len); sha256_write(&ctx, sig, sig_len);
    sha256_finalize(&ctx, commit);
    size_t commit_index = SIZE_MAX, commit_count = 0;
    if (!txc->vout) return false;
    for (size_t i = 0; i < txc->vout->len; ++i) {
        const dogecoin_tx_out* out = vector_idx(txc->vout, i);
        if (!out || !out->script_pubkey) return false;
        const uint8_t* script = (const uint8_t*)out->script_pubkey->str;
        if (out->script_pubkey->len == 38 && script[0] == OP_RETURN &&
            script[1] == 36 && (!memcmp(script + 2, "FLC1", 4) ||
                                !memcmp(script + 2, "DIL2", 4) ||
                                !memcmp(script + 2, "RCG4", 4))) {
            if (memcmp(script + 2, tag4, 4) || memcmp(script + 6, commit, 32)) return false;
            commit_index = i; ++commit_count;
        }
    }
    if (commit_count != 1 || commit_index == 0 || txc->vout->len <= commit_index + 1 ||
        txc->vout->len - commit_index - 1 != txr_template->vin->len ||
        txr_template->vin->len > 255)
        return false;
    if (!pk_len || !sig_len || pk_len > UINT16_MAX || sig_len > UINT16_MAX ||
        pk_len > UINT16_MAX - sig_len) return false;
    size_t full_len = pk_len + sig_len;
    size_t count = txr_template->vin->len;
    const size_t part_capacity = DOGECOIN_PQC_CARRIER_MAX_CHUNKS *
                                 DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
    if ((full_len + part_capacity - 1) / part_capacity != count) return false;
    uint8_t* full = dogecoin_malloc(full_len);
    if (!full) return false;
    memcpy(full, pk, pk_len); memcpy(full + pk_len, sig, sig_len);
    dogecoin_pubkey sender_pub;
    dogecoin_pubkey_init(&sender_pub);
    dogecoin_pubkey_from_key(sender_key, &sender_pub);
    if (!sender_pub.compressed) { dogecoin_free(full); return false; }
    uint256_t txid;
    dogecoin_tx_hash(txc, txid);
    dogecoin_bool* seen = dogecoin_calloc(count, sizeof(dogecoin_bool));
    if (!seen) { dogecoin_free(full); return false; }
    dogecoin_tx* txr = v2_clone_tx(txr_template);
    if (!txr) { dogecoin_free(seen); dogecoin_free(full); return false; }
    memcpy(tag8, tag4, 4); memcpy(tag8 + 4, "FULL", 4);
    dogecoin_bool ok = true;
    for (size_t vi = 0; ok && vi < count; ++vi) {
        dogecoin_tx_in* in = vector_idx(txr->vin, vi);
        if (memcmp(in->prevout.hash, txid, sizeof(txid)) ||
            in->prevout.n <= commit_index || in->prevout.n >= txc->vout->len) { ok = false; break; }
        size_t part_index = in->prevout.n - commit_index - 1;
        if (part_index >= count || seen[part_index]) { ok = false; break; }
        seen[part_index] = true;
        dogecoin_pqc_carrier_v2_part part = {0};
        memcpy(part.tag, tag8, 8);
        part.part_index = part_index; part.part_total = count;
        part.restore_index = restore_index;
        part.pk_len = pk_len; part.full_len = full_len;
        memcpy(part.sender_pubkey, sender_pub.pubkey, 33);
        size_t pos = part_index * part_capacity;
        for (size_t j = 0; j < 3; ++j) {
            size_t n = full_len - pos;
            if (n > DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX)
                n = DOGECOIN_PQC_CARRIER_V2_CHUNK_MAX;
            part.chunks[j] = full + pos; part.chunk_len[j] = n; pos += n;
        }
        cstring *redeem = NULL, *spk = NULL;
        ok = dogecoin_pqc_carrier_v2_redeem(&part, &redeem) &&
             dogecoin_pqc_carrier_build_p2sh_scriptpubkey(redeem, &spk);
        const dogecoin_tx_out* carrier = vector_idx(txc->vout, in->prevout.n);
        ok = ok && cstr_equal(spk, carrier->script_pubkey);
        dogecoin_tx_in* target = vector_idx(txr->vin, vi);
        if (ok) {
            if (!target->script_sig) target->script_sig = cstr_new_sz(0);
            else cstr_resize(target->script_sig, 0);
            uint8_t sighash[32], der[72];
            size_t der_len = sizeof(der);
            ok = target->script_sig &&
                 dogecoin_tx_sighash32(txr, redeem, vi, SIGHASH_ALL, sighash) &&
                 dogecoin_key_sign_hash(sender_key, sighash, der, &der_len);
            if (ok) {
                uint8_t encoded[73];
                memcpy(encoded, der, der_len); encoded[der_len++] = SIGHASH_ALL;
                part.signature = encoded; part.signature_len = der_len;
                cstring* scriptsig = NULL;
                ok = dogecoin_pqc_carrier_v2_scriptsig(&part, &scriptsig);
                if (ok) { cstr_free(target->script_sig, true); target->script_sig = scriptsig; }
            }
        }
        if (spk) cstr_free(spk, true);
        if (redeem) cstr_free(redeem, true);
    }
    dogecoin_free(seen); dogecoin_free(full);
    if (ok) ok = dogecoin_pqc_carrier_v2_verify(
        txc, txr, prev_script, 0, 0, 0, 1, NULL);
    if (!ok) { dogecoin_tx_free(txr); return false; }
    *out_txr = txr;
    return true;
}

/**
 * @brief This function builds the carrier redeem script:
 * OP_DROP OP_DROP OP_DROP OP_DROP OP_DROP OP_1.  This script
 * always succeeds after consuming the five data pushes in the
 * scriptSig, allowing miners to accept the TX_R spend.
 *
 * @param out_redeem The pointer to receive the allocated redeem script.
 *
 * @return true if the script was built, false on error.
 */
dogecoin_bool dogecoin_pqc_carrier_build_redeemscript(cstring** out_redeem)
{
    if (!out_redeem) return false;
    cstring* r = cstr_new_sz(8);
    if (!r) return false;
    for (int i = 0; i < 5; i++) {
        uint8_t op_drop = OP_DROP;
        cstr_append_buf(r, &op_drop, 1);
    }
    uint8_t op_true = OP_1;
    cstr_append_buf(r, &op_true, 1);
    *out_redeem = r;
    return true;
}

/**
 * @brief This function builds the P2SH scriptPubKey
 * (OP_HASH160 <hash160(redeem)> OP_EQUAL) from the carrier
 * redeem script.  Used to create the carrier outputs in TX_C.
 *
 * @param redeem The pointer to the redeem script.
 * @param out_spk The pointer to receive the allocated scriptPubKey.
 *
 * @return true if the scriptPubKey was built, false on error.
 */
dogecoin_bool dogecoin_pqc_carrier_build_p2sh_scriptpubkey(const cstring* redeem, cstring** out_spk)
{
    if (!redeem || !out_spk) return false;
    uint8_t h160[20];
    hash160((const uint8_t*)redeem->str, redeem->len, h160);
    cstring* spk = cstr_new_sz(23);
    if (!spk) return false;

    uint8_t op_hash160 = OP_HASH160;
    uint8_t push20 = 0x14;
    uint8_t op_equal = OP_EQUAL;
    cstr_append_buf(spk, &op_hash160, 1);
    cstr_append_buf(spk, &push20, 1);
    cstr_append_buf(spk, h160, sizeof(h160));
    cstr_append_buf(spk, &op_equal, 1);
    *out_spk = spk;
    return true;
}

/**
 * @brief This function builds a single carrier-part scriptSig
 * for TX_R.  Layout: <tag8> <8-byte-hdr> <chunk0..chunk4>
 * <redeemscript>.  The header encodes version, part index/total,
 * and the public-key and full-payload lengths so the SPV parser
 * can reassemble across parts.
 *
 * @param tag8 The 8-byte algorithm tag.
 * @param part_index The zero-based index of this part.
 * @param part_total The total number of parts.
 * @param pk_len The public key length encoded in the header.
 * @param full_len The full payload length encoded in the header.
 * @param part_data The pointer to this part's data payload.
 * @param part_data_len The length of the part data.
 * @param redeem The pointer to the redeem script.
 * @param out_scriptsig The pointer to receive the allocated scriptSig.
 *
 * @return true if the scriptSig was built, false on error.
 */
dogecoin_bool dogecoin_pqc_carrier_build_part_scriptsig(
    const char tag8[DOGECOIN_PQC_CARRIER_TAG_LEN],
    uint8_t part_index,
    uint8_t part_total,
    uint16_t pk_len,
    uint16_t full_len,
    const uint8_t* part_data,
    size_t part_data_len,
    const cstring* redeem,
    cstring** out_scriptsig)
{
    if (!tag8 || !redeem || !out_scriptsig) return false;
    if (part_total == 0) return false;
    if (part_data_len > DOGECOIN_PQC_CARRIER_MAX_CHUNKS * DOGECOIN_PQC_CARRIER_CHUNK_MAX) return false;

    uint8_t hdr[DOGECOIN_PQC_CARRIER_HDR_LEN];
    hdr[0] = 0x01;
    hdr[1] = part_index;
    hdr[2] = part_total;
    hdr[3] = 0x00;
    hdr[4] = (uint8_t)((pk_len >> 8) & 0xff);
    hdr[5] = (uint8_t)(pk_len & 0xff);
    hdr[6] = (uint8_t)((full_len >> 8) & 0xff);
    hdr[7] = (uint8_t)(full_len & 0xff);

    cstring* ss = cstr_new_sz(2048);
    if (!ss) return false;

    script_push_data(ss, (const uint8_t*)tag8, DOGECOIN_PQC_CARRIER_TAG_LEN);
    script_push_data(ss, hdr, sizeof(hdr));

    size_t off = 0;
    for (size_t i = 0; i < DOGECOIN_PQC_CARRIER_MAX_CHUNKS; i++) {
        size_t n = 0;
        if (off < part_data_len) {
            n = part_data_len - off;
            if (n > DOGECOIN_PQC_CARRIER_CHUNK_MAX) n = DOGECOIN_PQC_CARRIER_CHUNK_MAX;
            script_push_data(ss, part_data + off, n);
            off += n;
        } else {
            script_push_data(ss, NULL, 0);
        }
    }

    script_push_data(ss, (const uint8_t*)redeem->str, redeem->len);
    *out_scriptsig = ss;
    return true;
}

/**
 * @brief This function parses a carrier-part scriptSig produced
 * by dogecoin_pqc_carrier_build_part_scriptsig().  Extracts the
 * 8-byte tag, part index/total, pk/full lengths, the concatenated
 * data payload, and the redeem script.  Caller must free
 * *out_part_data with dogecoin_free() and *out_redeem with
 * cstr_free().
 *
 * @param scriptsig The pointer to the scriptSig to parse.
 * @param out_tag8 The output buffer for the 8-byte tag (null-terminated).
 * @param out_part_index The pointer to receive the part index.
 * @param out_part_total The pointer to receive the part total.
 * @param out_pk_len The pointer to receive the public key length.
 * @param out_full_len The pointer to receive the full payload length.
 * @param out_part_data The pointer to receive the allocated data payload.
 * @param out_part_data_len The pointer to receive the data payload length.
 * @param out_redeem The pointer to receive the allocated redeem script.
 *
 * @return true if parsing succeeded, false on error.
 */
dogecoin_bool dogecoin_pqc_carrier_parse_part_scriptsig(
    const cstring* scriptsig,
    char out_tag8[DOGECOIN_PQC_CARRIER_TAG_LEN + 1],
    uint8_t* out_part_index,
    uint8_t* out_part_total,
    uint16_t* out_pk_len,
    uint16_t* out_full_len,
    uint8_t** out_part_data,
    size_t* out_part_data_len,
    cstring** out_redeem)
{
    if (!scriptsig || !out_tag8 || !out_part_index || !out_part_total || !out_pk_len || !out_full_len ||
        !out_part_data || !out_part_data_len || !out_redeem) {
        return false;
    }

    const uint8_t* s = (const uint8_t*)scriptsig->str;
    size_t slen = scriptsig->len;
    size_t o = 0;
    const uint8_t* p = NULL;
    size_t n = 0;

    if (!read_push(s, slen, &o, &p, &n) || n != DOGECOIN_PQC_CARRIER_TAG_LEN) return false;
    memcpy(out_tag8, p, DOGECOIN_PQC_CARRIER_TAG_LEN);
    out_tag8[DOGECOIN_PQC_CARRIER_TAG_LEN] = '\0';

    if (!read_push(s, slen, &o, &p, &n) || n != DOGECOIN_PQC_CARRIER_HDR_LEN) return false;
    if (p[0] != 0x01) return false;
    *out_part_index = p[1];
    *out_part_total = p[2];
    *out_pk_len = (uint16_t)((p[4] << 8) | p[5]);
    *out_full_len = (uint16_t)((p[6] << 8) | p[7]);

    uint8_t* buf = (uint8_t*)dogecoin_malloc(DOGECOIN_PQC_CARRIER_MAX_CHUNKS * DOGECOIN_PQC_CARRIER_CHUNK_MAX);
    if (!buf) return false;
    size_t w = 0;
    for (size_t i = 0; i < DOGECOIN_PQC_CARRIER_MAX_CHUNKS; i++) {
        if (!read_push(s, slen, &o, &p, &n)) {
            dogecoin_free(buf);
            return false;
        }
        if (n > DOGECOIN_PQC_CARRIER_CHUNK_MAX) {
            dogecoin_free(buf);
            return false;
        }
        if (n && p) {
            memcpy(buf + w, p, n);
            w += n;
        }
    }

    if (!read_push(s, slen, &o, &p, &n)) {
        dogecoin_free(buf);
        return false;
    }
    cstring* r = cstr_new_buf(p, n);
    if (!r) {
        dogecoin_free(buf);
        return false;
    }

    *out_part_data = buf;
    *out_part_data_len = w;
    *out_redeem = r;
    return true;
}

/**
 * @brief This function appends P2SH carrier outputs to a
 * transaction (TX_C).  Creates part_total outputs, each paying
 * value koinu to carrier_spk.  TX_R will later spend each
 * output with its carrier scriptSig.
 *
 * @param tx The pointer to the transaction to modify.
 * @param carrier_spk The P2SH scriptPubKey for carrier outputs.
 * @param value The value in koinu for each carrier output.
 * @param part_total The number of carrier outputs to add.
 *
 * @return true if outputs were added, false on error.
 */
dogecoin_bool dogecoin_tx_add_pqc_carrier_outputs(
    dogecoin_tx* tx,
    const cstring* carrier_spk,
    uint64_t value,
    uint8_t part_total)
{
    if (!tx || !carrier_spk || part_total == 0) return false;
    for (uint8_t i = 0; i < part_total; i++) {
        dogecoin_tx_out* out = dogecoin_tx_out_new();
        if (!out) return false;
        out->value = value;
        if (out->script_pubkey) cstr_free(out->script_pubkey, true);
        out->script_pubkey = cstr_new_buf((const uint8_t*)carrier_spk->str, carrier_spk->len);
        if (!out->script_pubkey) {
            dogecoin_tx_out_free(out);
            return false;
        }
        vector_add(tx->vout, out);
    }
    return true;
}

dogecoin_bool dogecoin_pqc_carrier_v2_verify(
    const dogecoin_tx* txc, const dogecoin_tx* txr,
    const cstring* input0_prevout_script,
    uint32_t txc_height, uint32_t txc_position,
    uint32_t txr_height, uint32_t txr_position,
    uint8_t out_sighash[32])
{
    if (out_sighash) memset(out_sighash, 0, 32);
    if (!txc || !txr || !input0_prevout_script ||
        !txc->vin || !txc->vin->len || !txc->vout || !txr->vin || !txr->vout ||
        txr_height < txc_height || txr_height - txc_height > 144 ||
        (txr_height == txc_height && txr_position <= txc_position))
        return false;
    for (size_t i = 0; i < txc->vin->len; ++i) {
        const dogecoin_tx_in* in = vector_idx(txc->vin, i);
        if (!in || !in->script_sig) return false;
    }
    for (size_t i = 0; i < txr->vin->len; ++i) {
        const dogecoin_tx_in* in = vector_idx(txr->vin, i);
        if (!in || !in->script_sig) return false;
    }
    for (size_t i = 0; i < txr->vout->len; ++i)
        if (!vector_idx(txr->vout, i)) return false;

    size_t commit_index = 0, commits = 0;
    const uint8_t* commitment = NULL;
    uint8_t tag[8];
    for (size_t i = 0; i < txc->vout->len; ++i) {
        const dogecoin_tx_out* out = vector_idx(txc->vout, i);
        if (!out || !out->script_pubkey) return false;
        const uint8_t* s = (const uint8_t*)out->script_pubkey->str;
        if (out->script_pubkey->len == 38 && s[0] == OP_RETURN && s[1] == 36 &&
            (!memcmp(s + 2, "FLC1", 4) || !memcmp(s + 2, "DIL2", 4) ||
             !memcmp(s + 2, "RCG4", 4))) {
            if (out->value != 0) return false;
            ++commits;
            commit_index = i;
            commitment = s + 6;
            memcpy(tag, s + 2, 4);
            memcpy(tag + 4, "FULL", 4);
        }
    }
    if (commits != 1 || commit_index == 0 || txc->vout->len <= commit_index + 1 ||
        txc->vout->len - commit_index - 1 > 255)
        return false;
    size_t total = txc->vout->len - commit_index - 1;
    dogecoin_pqc_carrier_v2_part parts[255];
    dogecoin_bool seen_parts[255] = {0}, seen_outputs[255] = {0};
    uint256_t txid;
    dogecoin_tx_hash(txc, txid);
    size_t found = 0;
    int64_t carrier_value = 0;
    for (size_t i = 0; i < txr->vin->len; ++i) {
        const dogecoin_tx_in* in = vector_idx(txr->vin, i);
        if (!in || memcmp(in->prevout.hash, txid, sizeof(txid)) ||
            in->prevout.n <= commit_index || in->prevout.n >= txc->vout->len)
            continue;
        size_t output_index = in->prevout.n - commit_index - 1;
        dogecoin_pqc_carrier_v2_part part;
        if (seen_outputs[output_index] || !dogecoin_pqc_carrier_v2_parse(in->script_sig, &part) ||
            memcmp(part.tag, tag, 8) || part.part_total != total ||
            part.part_index >= total || seen_parts[part.part_index])
            return false;
        const dogecoin_tx_out* carrier = vector_idx(txc->vout, in->prevout.n);
        if (carrier->value < 0 || carrier->value > INT64_MAX - carrier_value) return false;
        carrier_value += carrier->value;
        cstring *redeem = NULL, *spk = NULL;
        if (!dogecoin_pqc_carrier_v2_redeem(&part, &redeem)) return false;
        dogecoin_bool ok = dogecoin_pqc_carrier_build_p2sh_scriptpubkey(redeem, &spk) &&
            cstr_equal(spk, carrier->script_pubkey);
        uint8_t sighash[32], sig[73];
        memcpy(sig, part.signature, part.signature_len);
        ok = ok && dogecoin_tx_sighash32(txr, redeem, i, SIGHASH_ALL, sighash) &&
            dogecoin_ecc_verify_sig(part.sender_pubkey, true, sighash, sig, part.signature_len - 1);
        if (spk) cstr_free(spk, true);
        cstr_free(redeem, true);
        if (!ok) return false;
        seen_outputs[output_index] = true;
        seen_parts[part.part_index] = true;
        parts[part.part_index] = part;
        ++found;
    }
    if (found != total) return false;
    const dogecoin_pqc_carrier_v2_part* first = &parts[0];
    if (first->restore_index >= commit_index) return false;
    size_t length = 0;
    for (size_t i = 0; i < total; ++i) {
        if (parts[i].pk_len != first->pk_len || parts[i].full_len != first->full_len ||
            parts[i].restore_index != first->restore_index) return false;
        for (size_t j = 0; j < 3; ++j) length += parts[i].chunk_len[j];
    }
    if (length != first->full_len) return false;
    uint8_t* payload = dogecoin_malloc(first->full_len);
    if (!payload) return false;
    size_t written = 0;
    for (size_t i = 0; i < total; ++i) {
        for (size_t j = 0; j < 3; ++j) {
            size_t n = parts[i].chunk_len[j];
            if (n) memcpy(payload + written, parts[i].chunks[j], n);
            written += n;
        }
    }
    uint8_t hash[32];
    sha256_raw(payload, first->full_len, hash);
    dogecoin_bool ok = memcmp(hash, commitment, 32) == 0;

    const dogecoin_tx_in* first_input = vector_idx(txc->vin, 0);
    const cstring* prev_script = input0_prevout_script;
    const uint8_t* script = (const uint8_t*)prev_script->str;
    const uint8_t *sig, *pub;
    size_t off = 0, siglen, publen;
    if (!first_input || !first_input->script_sig || prev_script->len != 25 ||
        script[0] != OP_DUP || script[1] != OP_HASH160 || script[2] != 20 ||
        script[23] != OP_EQUALVERIFY || script[24] != OP_CHECKSIG ||
        !v2_read_push((const uint8_t*)first_input->script_sig->str, first_input->script_sig->len,
                      &off, &sig, &siglen) ||
        !v2_read_push((const uint8_t*)first_input->script_sig->str, first_input->script_sig->len,
                      &off, &pub, &publen) ||
        off != first_input->script_sig->len || siglen < 9 || siglen > 73 || publen != 33 ||
        sig[siglen - 1] != SIGHASH_ALL ||
        (pub[0] != 2 && pub[0] != 3)) ok = false;
    uint8_t sigcopy[73], pubhash[20];
    if (ok) {
        hash160(pub, publen, pubhash);
        memcpy(sigcopy, sig, siglen);
        ok = !memcmp(pubhash, script + 3, 20) &&
            dogecoin_tx_sighash32(txc, prev_script, 0, sig[siglen - 1], hash) &&
            dogecoin_ecc_verify_sig(pub, true, hash, sigcopy, siglen - 1);
    }
    dogecoin_tx* base = NULL;
    if (ok) {
        base = dogecoin_tx_new();
        if (!base) ok = false;
    }
    if (ok) {
        dogecoin_tx_copy(base, txc);
        vector_remove_range(base->vout, commit_index, base->vout->len - commit_index);
        dogecoin_tx_out* restored = vector_idx(base->vout, first->restore_index);
        if (restored->value < 0 || restored->value > INT64_MAX - carrier_value) ok = false;
        else restored->value += carrier_value;
        if (ok) ok = dogecoin_tx_sighash32(base, prev_script, 0, sig[siglen - 1], hash);
    }
    if (ok) {
        const uint8_t* pq_sig = payload + first->pk_len;
        size_t pq_sig_len = first->full_len - first->pk_len;
        ok = v2_pq_verify(tag, payload, first->pk_len, hash, 32, pq_sig, pq_sig_len);
    }
    if (ok && out_sighash) memcpy(out_sighash, hash, 32);
    if (base) dogecoin_tx_free(base);
    dogecoin_free(payload);
    return ok;
}

#if defined(USE_LIBOQS) || defined(USE_RACCOON_G)

/**
 * @brief Extract PQC pubkey+sig from carrier-format scriptSigs in a transaction.
 *
 * Handles both single-part carriers (Falcon-512) and multi-part carriers
 * (Dilithium2 with 3 parts, Raccoon-G with 24 parts).  Multi-part payloads
 * are reassembled by collecting all carrier-tagged vins, ordering by
 * part_index, and concatenating.
 *
 * @param tx The transaction to scan.
 * @param out_algo The detected PQC algorithm.
 * @param out_pk Pointer into carrier_buf for the public key.
 * @param out_pk_len Length of the public key.
 * @param out_sig Pointer into carrier_buf for the signature.
 * @param out_sig_len Length of the signature.
 * @param out_vin_index Index of the first carrier vin.
 * @param carrier_buf Reassembled payload buffer (caller frees with dogecoin_free).
 * @param carrier_buf_len Total length of reassembled payload.
 *
 * @return true if carrier data was extracted, false otherwise.
 */
dogecoin_bool dogecoin_pqc_carrier_extract_scriptsig(
    const dogecoin_tx* tx,
    dogecoin_pqc_algo_t* out_algo,
    const uint8_t** out_pk, size_t* out_pk_len,
    const uint8_t** out_sig, size_t* out_sig_len,
    size_t* out_vin_index,
    uint8_t** carrier_buf, size_t* carrier_buf_len)
{
    if (!tx || !out_algo || !out_pk || !out_pk_len || !out_sig || !out_sig_len || !out_vin_index || !carrier_buf || !carrier_buf_len)
        return false;
    *carrier_buf = NULL;
    *carrier_buf_len = 0;

    /* First pass: find any carrier-tagged vin to discover algo and part_total */
    dogecoin_pqc_algo_t algo = DOGECOIN_PQC_ALGO_FALCON;
    uint8_t discovered_total = 0;
    uint16_t discovered_pk_len = 0;
    uint16_t discovered_full_len = 0;
    size_t first_vin = 0;
    dogecoin_bool found_any = false;
    char match_tag[DOGECOIN_PQC_CARRIER_TAG_LEN + 1];

    for (size_t vin = 0; vin < tx->vin->len; vin++) {
        dogecoin_tx_in* tx_in = vector_idx(tx->vin, vin);
        if (!tx_in || !tx_in->script_sig || tx_in->script_sig->len < 20)
            continue;
        char tag8[DOGECOIN_PQC_CARRIER_TAG_LEN + 1];
        uint8_t pi = 0, pt = 0;
        uint16_t pk_l = 0, fl = 0;
        uint8_t* pd = NULL;
        size_t pdl = 0;
        cstring* rd = NULL;
        if (!dogecoin_pqc_carrier_parse_part_scriptsig(tx_in->script_sig, tag8, &pi, &pt,
                                                        &pk_l, &fl, &pd, &pdl, &rd)) {
            continue;
        }
        if (pd) dogecoin_free(pd);
        if (rd) cstr_free(rd, true);

        if (memcmp(tag8, "FLC1FULL", 8) == 0)
            algo = DOGECOIN_PQC_ALGO_FALCON;
        else if (memcmp(tag8, "DIL2FULL", 8) == 0)
            algo = DOGECOIN_PQC_ALGO_DILITHIUM;
#ifdef USE_RACCOON_G
        else if (memcmp(tag8, "RCG4FULL", 8) == 0)
            algo = DOGECOIN_PQC_ALGO_RACCOONG;
#endif
        else
            continue;

        memcpy(match_tag, tag8, DOGECOIN_PQC_CARRIER_TAG_LEN + 1);
        discovered_total = pt;
        discovered_pk_len = pk_l;
        discovered_full_len = fl;
        first_vin = vin;
        found_any = true;
        break;
    }

    if (!found_any || discovered_total == 0 || discovered_pk_len == 0 ||
        discovered_pk_len >= discovered_full_len)
        return false;

    /* Allocate part collection arrays */
    uint8_t** parts_data = (uint8_t**)dogecoin_calloc(discovered_total, sizeof(uint8_t*));
    size_t*  parts_len  = (size_t*)dogecoin_calloc(discovered_total, sizeof(size_t));
    if (!parts_data || !parts_len) {
        if (parts_data) dogecoin_free(parts_data);
        if (parts_len) dogecoin_free(parts_len);
        return false;
    }

    uint8_t parts_found = 0;

    /* Second pass: collect all parts with matching tag */
    for (size_t vin = 0; vin < tx->vin->len; vin++) {
        dogecoin_tx_in* tx_in = vector_idx(tx->vin, vin);
        if (!tx_in || !tx_in->script_sig || tx_in->script_sig->len < 20)
            continue;
        char tag8[DOGECOIN_PQC_CARRIER_TAG_LEN + 1];
        uint8_t pi = 0, pt = 0;
        uint16_t pk_l = 0, fl = 0;
        uint8_t* pd = NULL;
        size_t pdl = 0;
        cstring* rd = NULL;
        if (!dogecoin_pqc_carrier_parse_part_scriptsig(tx_in->script_sig, tag8, &pi, &pt,
                                                        &pk_l, &fl, &pd, &pdl, &rd)) {
            continue;
        }
        if (rd) cstr_free(rd, true);

        if (memcmp(tag8, match_tag, DOGECOIN_PQC_CARRIER_TAG_LEN) != 0) {
            if (pd) dogecoin_free(pd);
            continue;
        }

        if (pt != discovered_total || pi >= discovered_total ||
            pk_l != discovered_pk_len || fl != discovered_full_len ||
            parts_data[pi]) {
            if (pd) dogecoin_free(pd);
            goto invalid_parts;
        }
        parts_data[pi] = pd;
        parts_len[pi] = pdl;
        parts_found++;
    }

    /* Verify all parts were collected */
    if (parts_found != discovered_total) {
invalid_parts:
        for (uint8_t i = 0; i < discovered_total; i++) {
            if (parts_data[i]) dogecoin_free(parts_data[i]);
        }
        dogecoin_free(parts_data);
        dogecoin_free(parts_len);
        return false;
    }

    /* Reassemble full payload: concatenate parts in order */
    size_t total_len = 0;
    for (uint8_t i = 0; i < discovered_total; i++)
        total_len += parts_len[i];

    if (total_len < (size_t)discovered_full_len)
        goto invalid_parts;

    /* Truncate to full_len if parts carry padding beyond payload */
    if (total_len > (size_t)discovered_full_len)
        total_len = (size_t)discovered_full_len;

    uint8_t* full_buf = (uint8_t*)dogecoin_malloc(total_len);
    if (!full_buf) {
        for (uint8_t i = 0; i < discovered_total; i++) {
            if (parts_data[i]) dogecoin_free(parts_data[i]);
        }
        dogecoin_free(parts_data);
        dogecoin_free(parts_len);
        return false;
    }

    size_t offset = 0;
    for (uint8_t i = 0; i < discovered_total; i++) {
        size_t copy_len = parts_len[i];
        if (offset + copy_len > total_len)
            copy_len = total_len - offset;
        if (copy_len > 0)
            memcpy(full_buf + offset, parts_data[i], copy_len);
        offset += copy_len;
        dogecoin_free(parts_data[i]);
    }
    dogecoin_free(parts_data);
    dogecoin_free(parts_len);

    /* Split into pk and sig */
    if (total_len < (size_t)(discovered_pk_len + 1) || discovered_pk_len == 0) {
        dogecoin_free(full_buf);
        return false;
    }

    size_t sig_len = total_len - discovered_pk_len;
    *out_algo = algo;
    *out_pk = full_buf;
    *out_pk_len = discovered_pk_len;
    *out_sig = full_buf + discovered_pk_len;
    *out_sig_len = sig_len;
    *out_vin_index = first_vin;
    *carrier_buf = full_buf;
    *carrier_buf_len = total_len;
    return true;
}

/**
 * @brief Verify a PQC carrier reveal by reconstructing TX_BASE from raw TX_C
 * bytes, deriving the sighash32, and verifying the PQC signature over it.
 *
 * TX_BASE is reconstructed from TX_C by stripping the OP_RETURN commitment
 * output and all canonical P2SH carrier outputs, then restoring the total
 * carrier value to the first output.  This is the same transaction template
 * that was signed when the PQC signature was originally produced.
 *
 * @param algo The PQC algorithm.
 * @param txc_raw The serialized TX_C bytes.
 * @param txc_raw_len The length of the serialized TX_C.
 * @param pk The PQC public key bytes.
 * @param pk_len The length of the public key.
 * @param sig The PQC signature bytes.
 * @param sig_len The length of the signature.
 * @param out_sighash Output buffer for the computed 32-byte sighash (zeroed on failure).
 *
 * @return true iff the PQC signature verified successfully over the sighash.
 */
dogecoin_bool dogecoin_pqc_carrier_verify_reveal(
    dogecoin_pqc_algo_t algo,
    const uint8_t* txc_raw,
    size_t txc_raw_len,
    const uint8_t* pk,
    size_t pk_len,
    const uint8_t* sig,
    size_t sig_len,
    uint8_t out_sighash[32])
{
    if (out_sighash) memset(out_sighash, 0, 32);
    if (!txc_raw || txc_raw_len == 0 || !pk || pk_len == 0 || !sig || sig_len == 0)
        return false;

    dogecoin_tx* txc = dogecoin_tx_new();
    if (!txc) return false;
    size_t consumed = 0;
    if (!dogecoin_tx_deserialize(txc_raw, txc_raw_len, txc, &consumed)) {
        dogecoin_tx_free(txc);
        return false;
    }

    /* Build TX_BASE by removing the OP_RETURN and P2SH carrier outputs.
       Precompute the canonical carrier P2SH scriptPubKey for exact matching. */
    uint8_t carrier_redeem[6] = {0x75, 0x75, 0x75, 0x75, 0x75, 0x51};
    uint8_t carrier_sha[32];
    sha256_raw(carrier_redeem, sizeof(carrier_redeem), carrier_sha);
    uint8_t carrier_h160[20];
    rmd160(carrier_sha, sizeof(carrier_sha), carrier_h160);
    uint8_t carrier_spk[23];
    carrier_spk[0]  = 0xa9; /* OP_HASH160 */
    carrier_spk[1]  = 0x14; /* PUSH 20 bytes */
    memcpy(carrier_spk + 2, carrier_h160, 20);
    carrier_spk[22] = 0x87; /* OP_EQUAL */

    dogecoin_tx* tx_base = dogecoin_tx_new();
    if (!tx_base) {
        dogecoin_tx_free(txc);
        return false;
    }
    tx_base->version = txc->version;
    tx_base->locktime = txc->locktime;

    for (size_t vi = 0; vi < txc->vin->len; vi++) {
        dogecoin_tx_in* orig = vector_idx(txc->vin, vi);
        dogecoin_tx_in* copy = dogecoin_tx_in_new();
        if (!copy) {
            dogecoin_tx_free(tx_base);
            dogecoin_tx_free(txc);
            return false;
        }
        memcpy(copy->prevout.hash, orig->prevout.hash, sizeof(copy->prevout.hash));
        copy->prevout.n = orig->prevout.n;
        copy->sequence = orig->sequence;
        if (orig->script_sig && orig->script_sig->len > 0) {
            /* Free the default empty cstring that dogecoin_tx_in_new()
               allocates before overwriting, then propagate OOM on failure. */
            if (copy->script_sig) cstr_free(copy->script_sig, true);
            copy->script_sig = cstr_new_buf(orig->script_sig->str, orig->script_sig->len);
            if (!copy->script_sig) {
                dogecoin_tx_in_free(copy);
                dogecoin_tx_free(tx_base);
                dogecoin_tx_free(txc);
                return false;
            }
        }
        vector_add(tx_base->vin, copy);
    }

    uint64_t carrier_total = 0;
    for (size_t vo = 0; vo < txc->vout->len; vo++) {
        dogecoin_tx_out* orig = vector_idx(txc->vout, vo);
        /* Skip OP_RETURN (nulldata) outputs */
        if (orig->script_pubkey && orig->script_pubkey->len > 0 &&
            (uint8_t)orig->script_pubkey->str[0] == 0x6a) {
            continue;
        }
        /* Skip canonical P2SH carrier outputs — exact match only */
        if (orig->script_pubkey && orig->script_pubkey->len == 23 &&
            memcmp(orig->script_pubkey->str, carrier_spk, 23) == 0) {
            carrier_total += orig->value;
            continue;
        }
        dogecoin_tx_out* copy = dogecoin_tx_out_new();
        if (!copy) {
            dogecoin_tx_free(tx_base);
            dogecoin_tx_free(txc);
            return false;
        }
        copy->value = orig->value;
        if (orig->script_pubkey && orig->script_pubkey->len > 0) {
            if (copy->script_pubkey) cstr_free(copy->script_pubkey, true);
            copy->script_pubkey = cstr_new_buf(orig->script_pubkey->str, orig->script_pubkey->len);
            if (!copy->script_pubkey) {
                dogecoin_tx_out_free(copy);
                dogecoin_tx_free(tx_base);
                dogecoin_tx_free(txc);
                return false;
            }
        }
        vector_add(tx_base->vout, copy);
    }

    /* Restore carrier cost to first output (was deducted during TX_C construction) */
    if (carrier_total > 0 && tx_base->vout->len > 0) {
        dogecoin_tx_out* first_out = vector_idx(tx_base->vout, 0);
        first_out->value += carrier_total;
    }

    dogecoin_bool verified = false;
    if (txc->vin->len > 0) {
        dogecoin_tx_in* first_in = vector_idx(txc->vin, 0);
        /* Validate P2PKH scriptSig bounds */
        if (first_in->script_sig &&
            first_in->script_sig->len >= DOGECOIN_PQC_MIN_P2PKH_SCRIPTSIG_LEN &&
            first_in->script_sig->len <= DOGECOIN_PQC_MAX_P2PKH_SCRIPTSIG_LEN) {
            const uint8_t* ss = (const uint8_t*)first_in->script_sig->str;
            size_t sslen = first_in->script_sig->len;
            size_t pos = 0;
            uint8_t sig_push_len = ss[pos++];
            /* Reject OP_PUSHDATA1/2/4 — DER sigs are always < 76 bytes */
            if (sig_push_len >= DOGECOIN_PQC_MIN_DER_SIG_PUSH_LEN &&
                sig_push_len <= DOGECOIN_PQC_MAX_DER_SIG_PUSH_LEN &&
                pos + sig_push_len <= sslen &&
                ss[pos] == 0x30 /* DER SEQUENCE */) {
                pos += sig_push_len;
                if (pos < sslen) {
                    uint8_t pk_push_len = ss[pos++];
                    if (pk_push_len == 33 && pos + 33 <= sslen) {
                        const uint8_t* ecdsa_pk = ss + pos;
                        /* Compute HASH160 of the pubkey */
                        uint8_t sha_out[32];
                        sha256_raw(ecdsa_pk, 33, sha_out);
                        uint8_t h160[20];
                        rmd160(sha_out, 32, h160);
                        /* Build P2PKH scriptPubKey */
                        cstring* spk = cstr_new_sz(25);
                        if (spk) {
                            uint8_t p2pkh_prefix[] = {0x76, 0xa9, 0x14};
                            uint8_t p2pkh_suffix[] = {0x88, 0xac};
                            cstr_append_buf(spk, p2pkh_prefix, 3);
                            cstr_append_buf(spk, h160, 20);
                            cstr_append_buf(spk, p2pkh_suffix, 2);

                            uint8_t sighash[32];
                            if (dogecoin_tx_sighash32(tx_base, spk, 0, SIGHASH_ALL, sighash)) {
                                if (out_sighash) memcpy(out_sighash, sighash, 32);
#ifdef USE_LIBOQS
                                if (algo == DOGECOIN_PQC_ALGO_FALCON)
                                    verified = dogecoin_falcon512_verify(pk, pk_len, sighash, 32, sig, sig_len);
                                else if (algo == DOGECOIN_PQC_ALGO_DILITHIUM)
                                    verified = dogecoin_dilithium2_verify(pk, pk_len, sighash, 32, sig, sig_len);
#endif
#ifdef USE_RACCOON_G
                                if (algo == DOGECOIN_PQC_ALGO_RACCOONG)
                                    verified = dogecoin_raccoong44_verify(pk, pk_len, sighash, 32, sig, sig_len);
#endif
                            }
                            cstr_free(spk, true);
                        }
                        /* If spk allocation failed, verified remains false — safer
                           than dereferencing a NULL cstring in cstr_append_buf. */
                    }
                }
            }
        }
    }

    dogecoin_tx_free(tx_base);
    dogecoin_tx_free(txc);
    return verified;
}

#endif /* USE_LIBOQS */
