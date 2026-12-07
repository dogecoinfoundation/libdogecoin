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
 * Byte-exact gate for thrc_hd_derive_priv / thrc_hd_derive_pub.
 *
 * The chain-code-driven tweak_seed derivation is libdogecoin-defined
 * (see src/raccoon_g/thrc.c::hd_derive_tweak_seed); the lattice math
 * (generate_tweak_keypair_from_seed + add_{public,signing}_keys) is taken
 * from upstream p-11/lattice-hd-wallets@461a5ed9 verbatim.
 *
 * Covers:
 *   (1) non-hardened derive_priv: child pk/sk match upstream;
 *   (2) non-hardened derive_pub:  child pk matches the priv-path pk;
 *   (3) hardened   derive_priv:   child pk/sk match upstream;
 *   (4) hardened   derive_pub:    rejected (returns false).
 */

#include <stdio.h>
#include <string.h>

#include <test/utest.h>
#include <dogecoin/pqc_raccoon.h>

#include "src/raccoon_g/raccoong.h"
#include "src/raccoon_g/thrc.h"
#include "test/data/raccoong_hd_derive_vectors.h"

static int first_byte_mismatch(const uint8_t* got, const uint8_t* want, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (got[i] != want[i]) return (int)i;
    }
    return -1;
}

void test_raccoong_hd_derive(void)
{
    u_assert_int_eq(RACCOONG_PK_BYTES, RACCOONG_HD_PK_BYTES);
    u_assert_int_eq(RACCOONG_SK_BYTES, RACCOONG_HD_SK_BYTES);

    static uint8_t child_pk[RACCOONG_PK_BYTES];
    static uint8_t child_sk[RACCOONG_SK_BYTES];

    /* (1) Non-hardened: derive_priv must produce the exact child pk/sk. */
    memset(child_pk, 0xff, sizeof(child_pk));
    memset(child_sk, 0xff, sizeof(child_sk));
    u_assert_int_eq(raccoong_hd_derive_priv(
                        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX, false,
                        child_sk, sizeof(child_sk),
                        child_pk, sizeof(child_pk)),
                    1);
    int diff = first_byte_mismatch(child_pk, raccoong_hd_nh_child_pk,
                                   sizeof(child_pk));
    if (diff >= 0) {
        fprintf(stderr, "NH child_pk mismatch at byte %d\n", diff);
    }
    u_assert_int_eq(diff, -1);
    diff = first_byte_mismatch(child_sk, raccoong_hd_nh_child_sk,
                               sizeof(child_sk));
    if (diff >= 0) {
        fprintf(stderr, "NH child_sk mismatch at byte %d\n", diff);
    }
    u_assert_int_eq(diff, -1);

    /* (2) Non-hardened derive_pub yields the same child_pk. */
    static uint8_t child_pk_pubonly[RACCOONG_PK_BYTES];
    memset(child_pk_pubonly, 0xff, sizeof(child_pk_pubonly));
    u_assert_int_eq(raccoong_hd_derive_pub(
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX,
                        child_pk_pubonly, sizeof(child_pk_pubonly)),
                    1);
    diff = first_byte_mismatch(child_pk_pubonly, raccoong_hd_nh_child_pk,
                               sizeof(child_pk_pubonly));
    u_assert_int_eq(diff, -1);

    /* (3) Hardened derive_priv with hardened=true. */
    memset(child_pk, 0xff, sizeof(child_pk));
    memset(child_sk, 0xff, sizeof(child_sk));
    u_assert_int_eq(raccoong_hd_derive_priv(
                        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX, true,
                        child_sk, sizeof(child_sk),
                        child_pk, sizeof(child_pk)),
                    1);
    diff = first_byte_mismatch(child_pk, raccoong_hd_h_child_pk,
                               sizeof(child_pk));
    u_assert_int_eq(diff, -1);
    diff = first_byte_mismatch(child_sk, raccoong_hd_h_child_sk,
                               sizeof(child_sk));
    u_assert_int_eq(diff, -1);

    static const uint8_t expected_child_chaincode[32] = {
        0xbc, 0xaf, 0x20, 0x41, 0xf0, 0x2a, 0x0d, 0xef,
        0x5d, 0xa6, 0x73, 0x85, 0x5e, 0x0d, 0xa1, 0x4f,
        0x7b, 0x48, 0x6d, 0x26, 0x34, 0xc7, 0x07, 0xb5,
        0xd3, 0x9e, 0x1c, 0xc5, 0x68, 0x81, 0xf4, 0x00
    };
    static const uint8_t expected_nonhardened_child_chaincode[32] = {
        0xdf, 0xaf, 0xfd, 0x4c, 0xd2, 0x14, 0xe0, 0xe6,
        0x27, 0xcb, 0x64, 0x14, 0x5f, 0xc9, 0x75, 0x51,
        0xed, 0x0a, 0x61, 0xad, 0x74, 0x09, 0xcd, 0x92,
        0x9e, 0xd6, 0xdf, 0x34, 0xc8, 0xd1, 0xf0, 0x08
    };
    uint8_t child_chaincode[32];
    memset(child_pk, 0xff, sizeof(child_pk));
    memset(child_sk, 0xff, sizeof(child_sk));
    memset(child_chaincode, 0xff, sizeof(child_chaincode));
    u_assert_int_eq(thrc_hd_derive_priv_with_chaincode(
                        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX, true,
                        child_chaincode, child_sk, sizeof(child_sk),
                        child_pk, sizeof(child_pk)),
                    1);
    u_assert_int_eq(first_byte_mismatch(child_chaincode, expected_child_chaincode,
                                        sizeof(child_chaincode)), -1);
    u_assert_int_eq(first_byte_mismatch(child_pk, raccoong_hd_h_child_pk,
                                        sizeof(child_pk)), -1);
    u_assert_int_eq(first_byte_mismatch(child_sk, raccoong_hd_h_child_sk,
                                        sizeof(child_sk)), -1);

    u_assert_int_eq(thrc_hd_derive_pub_with_chaincode(
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX,
                        child_chaincode, child_pk_pubonly, sizeof(child_pk_pubonly)),
                    1);
    u_assert_int_eq(first_byte_mismatch(child_chaincode,
                                        expected_nonhardened_child_chaincode,
                                        sizeof(child_chaincode)), -1);
    u_assert_int_eq(first_byte_mismatch(child_pk_pubonly, raccoong_hd_nh_child_pk,
                                        sizeof(child_pk_pubonly)), -1);

    /* Hardened pub-only path must be rejected. */
    u_assert_int_eq(raccoong_hd_derive_pub(
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode,
                        RACCOONG_HD_INDEX | 0x80000000u,
                        child_pk_pubonly, sizeof(child_pk_pubonly)),
                    0);
    u_assert_int_eq(raccoong_hd_derive_priv(
                        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX | 0x80000000u, true,
                        child_sk, sizeof(child_sk),
                        child_pk, sizeof(child_pk)),
                    0);

    /* Negative: wrong child buffer length on derive_priv. */
    u_assert_int_eq(raccoong_hd_derive_priv(
                        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
                        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk),
                        raccoong_hd_chaincode, RACCOONG_HD_INDEX, false,
                        child_sk, sizeof(child_sk) - 1,
                        child_pk, sizeof(child_pk)),
                    0);

    /* Public private derivation returns the hardened child and chaincode. */
    uint8_t *api_sk = NULL, *api_pk = NULL;
    size_t api_sk_len = 0, api_pk_len = 0;
    uint8_t api_chaincode[32];
    u_assert_true(dogecoin_raccoong44_hd_derive_priv_with_chaincode(
        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk), raccoong_hd_chaincode,
        RACCOONG_HD_INDEX, true, api_chaincode,
        &api_sk, &api_sk_len, &api_pk, &api_pk_len));
    u_assert_int_eq(api_sk_len, sizeof(raccoong_hd_h_child_sk));
    u_assert_int_eq(api_pk_len, sizeof(raccoong_hd_h_child_pk));
    u_assert_int_eq(first_byte_mismatch(api_chaincode, expected_child_chaincode,
                                        sizeof(api_chaincode)), -1);
    u_assert_int_eq(first_byte_mismatch(api_sk, raccoong_hd_h_child_sk,
                                        api_sk_len), -1);
    u_assert_int_eq(first_byte_mismatch(api_pk, raccoong_hd_h_child_pk,
                                        api_pk_len), -1);
    dogecoin_free(api_sk);
    dogecoin_free(api_pk);
    api_sk = NULL;
    api_pk = NULL;

    /* Non-hardened private/public derivation must agree with the KATs. */
    u_assert_true(dogecoin_raccoong44_hd_derive_priv_with_chaincode(
        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk), raccoong_hd_chaincode,
        RACCOONG_HD_INDEX, false, api_chaincode,
        &api_sk, &api_sk_len, &api_pk, &api_pk_len));
    u_assert_int_eq(first_byte_mismatch(api_chaincode,
                                        expected_nonhardened_child_chaincode,
                                        sizeof(api_chaincode)), -1);
    u_assert_int_eq(first_byte_mismatch(api_sk, raccoong_hd_nh_child_sk,
                                        api_sk_len), -1);
    u_assert_int_eq(first_byte_mismatch(api_pk, raccoong_hd_nh_child_pk,
                                        api_pk_len), -1);
    dogecoin_free(api_sk);
    dogecoin_free(api_pk);
    api_sk = NULL;
    api_pk = NULL;
    u_assert_true(dogecoin_raccoong44_hd_derive_pub_with_chaincode(
        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk), raccoong_hd_chaincode,
        RACCOONG_HD_INDEX, api_chaincode, &api_pk, &api_pk_len));
    u_assert_int_eq(first_byte_mismatch(api_chaincode,
                                        expected_nonhardened_child_chaincode,
                                        sizeof(api_chaincode)), -1);
    u_assert_int_eq(first_byte_mismatch(api_pk, raccoong_hd_nh_child_pk,
                                        api_pk_len), -1);
    dogecoin_free(api_pk);
    api_pk = NULL;

    u_assert_true(!dogecoin_raccoong44_hd_derive_priv(
        raccoong_hd_parent_sk, sizeof(raccoong_hd_parent_sk),
        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk), raccoong_hd_chaincode,
        RACCOONG_HD_INDEX | 0x80000000u, true,
        &api_sk, &api_sk_len, &api_pk, &api_pk_len));
    u_assert_true(!dogecoin_raccoong44_hd_derive_pub(
        raccoong_hd_parent_pk, sizeof(raccoong_hd_parent_pk), raccoong_hd_chaincode,
        RACCOONG_HD_INDEX | 0x80000000u, &api_pk, &api_pk_len));
}
