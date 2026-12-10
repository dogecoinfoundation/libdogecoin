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

#include <test/utest.h>

#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#endif

#include <dogecoin/mem.h>
#include <dogecoin/random.h>

#include "src/raccoon_g/thrc.h"

#include "test/data/raccoong_sign_vectors.h"

#ifndef _WIN32
static void* small_stack_roundtrip(void* result)
{
    uint8_t* pk = malloc(RACCOONG_PK_BYTES);
    uint8_t* sk = malloc(RACCOONG_SK_BYTES);
    uint8_t* sig = malloc(RACCOONG_SIG_BYTES);
    size_t sig_len = RACCOONG_SIG_BYTES;
    *(dogecoin_bool*)result = pk && sk && sig &&
        thrc_keygen_from_seed(kRaccoongSignKgSeed, pk, RACCOONG_PK_BYTES,
                              sk, RACCOONG_SK_BYTES) &&
        thrc_sign_with_random(sk, RACCOONG_SK_BYTES, kRaccoongSignMsg,
                              RACCOONG_SIGN_MSG_LEN, kRaccoongSignMasterRandom,
                              sig, &sig_len) &&
        thrc_verify(pk, RACCOONG_PK_BYTES, kRaccoongSignMsg,
                    RACCOONG_SIGN_MSG_LEN, sig, sig_len);
    if (sk) dogecoin_mem_zero(sk, RACCOONG_SK_BYTES);
    free(pk);
    free(sk);
    free(sig);
    return NULL;
}
#endif

static void fixed_random_init(void) {}

static dogecoin_bool fixed_random_bytes(uint8_t* buf, uint32_t len, uint8_t update_seed)
{
    (void)update_seed;
    if (len != sizeof(kRaccoongSignMasterRandom)) return false;
    memcpy(buf, kRaccoongSignMasterRandom, len);
    return true;
}

void test_raccoong_sign(void)
{
#ifndef _WIN32
    {
        pthread_attr_t attr;
        pthread_t thread;
        dogecoin_bool result = false;
        u_assert_int_eq(pthread_attr_init(&attr), 0);
        u_assert_int_eq(pthread_attr_setstacksize(&attr, 512 * 1024), 0);
        u_assert_int_eq(pthread_create(&thread, &attr, small_stack_roundtrip, &result), 0);
        u_assert_int_eq(pthread_attr_destroy(&attr), 0);
        u_assert_int_eq(pthread_join(thread, NULL), 0);
        u_assert_true(result);
    }
#endif
    /* Derive the keypair from the pinned kg_seed; must agree with the
     * existing byte-exact keypair fixture (Session 7d). */
    uint8_t* pk = (uint8_t*)malloc(RACCOONG_PK_BYTES);
    uint8_t* sk = (uint8_t*)malloc(RACCOONG_SK_BYTES);
    u_assert_true(pk && sk);
    u_assert_true(thrc_keygen_from_seed(kRaccoongSignKgSeed,
                                        pk, RACCOONG_PK_BYTES,
                                        sk, RACCOONG_SK_BYTES));

    /* --- 1. Byte-exact sign against the upstream fixture. */
    uint8_t* sig = (uint8_t*)malloc(RACCOONG_SIG_BYTES);
    u_assert_true(sig != NULL);
    size_t sig_len = RACCOONG_SIG_BYTES;
    u_assert_true(thrc_sign_with_random(sk, RACCOONG_SK_BYTES,
                                        kRaccoongSignMsg,
                                        RACCOONG_SIGN_MSG_LEN,
                                        kRaccoongSignMasterRandom,
                                        sig, &sig_len));
    u_assert_int_eq((int)sig_len, (int)RACCOONG_SIG_BYTES);
    u_assert_int_eq((int)RACCOONG_SIGN_EXPECTED_SIG_LEN, (int)RACCOONG_SIG_BYTES);
    u_assert_int_eq(memcmp(sig, kRaccoongSignExpectedSig,
                           RACCOONG_SIG_BYTES), 0);

    /* --- 2. Verify accepts the freshly produced signature. */
    u_assert_true(thrc_verify(pk, RACCOONG_PK_BYTES,
                              kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                              sig, RACCOONG_SIG_BYTES));

    /* --- 3. Verify accepts the checked-in expected bytes too. */
    u_assert_true(thrc_verify(pk, RACCOONG_PK_BYTES,
                              kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                              kRaccoongSignExpectedSig, RACCOONG_SIG_BYTES));

    /* Production signing with the reference RNG output must match the KAT. */
    {
        uint8_t* production_sig = (uint8_t*)malloc(RACCOONG_SIG_BYTES);
        u_assert_true(production_sig != NULL);
        size_t production_len = RACCOONG_SIG_BYTES;
        const dogecoin_rnd_mapper mapper = {fixed_random_init, fixed_random_bytes};
        dogecoin_rnd_set_mapper(mapper);
        dogecoin_bool signed_ok = thrc_sign(sk, RACCOONG_SK_BYTES,
                                             kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                             production_sig, &production_len);
        dogecoin_rnd_set_mapper_default();
        u_assert_true(signed_ok);
        u_assert_int_eq((int)production_len, (int)RACCOONG_SIGN_EXPECTED_SIG_LEN);
        u_assert_int_eq(memcmp(production_sig, kRaccoongSignExpectedSig,
                               RACCOONG_SIG_BYTES), 0);
        free(production_sig);
    }

    /* The reference signer emits an out-of-bounds response for this invalid key;
     * the verifier must still reject it. */
    {
        uint8_t* bad_sig = (uint8_t*)malloc(RACCOONG_SIG_BYTES);
        u_assert_true(bad_sig != NULL);
        uint8_t saved[7];
        uint8_t* coefficient = sk + RACCOONG_PK_BYTES;
        memcpy(saved, coefficient, sizeof(saved));
        uint64_t extreme = RACCOONG_Q / 2;
        for (size_t i = 0; i < sizeof(saved); ++i) {
            coefficient[i] = (uint8_t)(extreme >> (8 * i));
        }
        size_t bad_len = RACCOONG_SIG_BYTES;
        dogecoin_bool signed_ok = thrc_sign_with_random(
            sk, RACCOONG_SK_BYTES, kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
            kRaccoongSignMasterRandom, bad_sig, &bad_len);
        memcpy(coefficient, saved, sizeof(saved));
        u_assert_true(signed_ok);
        u_assert_true(!thrc_verify(pk, RACCOONG_PK_BYTES, kRaccoongSignMsg,
                                   RACCOONG_SIGN_MSG_LEN, bad_sig, bad_len));
        free(bad_sig);
    }

    /* --- 4. Tampered-signature rejection.  Flip a bit in each region. */
    {
        /* (a) corrupt c_hash. */
        uint8_t* tampered = (uint8_t*)malloc(RACCOONG_SIG_BYTES);
        u_assert_true(tampered != NULL);
        memcpy(tampered, sig, RACCOONG_SIG_BYTES);
        tampered[0] ^= 0x01;
        u_assert_int_eq((int)thrc_verify(pk, RACCOONG_PK_BYTES,
                                         kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                         tampered, RACCOONG_SIG_BYTES), 0);

        /* (b) corrupt a z coefficient near the start of the z region. */
        memcpy(tampered, sig, RACCOONG_SIG_BYTES);
        tampered[RACCOONG_C_HASH_BYTES] ^= 0x01;
        u_assert_int_eq((int)thrc_verify(pk, RACCOONG_PK_BYTES,
                                         kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                         tampered, RACCOONG_SIG_BYTES), 0);

        /* (c) corrupt the last byte of h. */
        memcpy(tampered, sig, RACCOONG_SIG_BYTES);
        tampered[RACCOONG_SIG_BYTES - 1] ^= 0x80;
        u_assert_int_eq((int)thrc_verify(pk, RACCOONG_PK_BYTES,
                                         kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                         tampered, RACCOONG_SIG_BYTES), 0);

        free(tampered);
    }

    /* --- 5. Verify rejects on wrong message. */
    {
        uint8_t wrong_msg[RACCOONG_SIGN_MSG_LEN];
        memcpy(wrong_msg, kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN);
        wrong_msg[0] ^= 0x01;
        u_assert_int_eq((int)thrc_verify(pk, RACCOONG_PK_BYTES,
                                         wrong_msg, RACCOONG_SIGN_MSG_LEN,
                                         sig, RACCOONG_SIG_BYTES), 0);
    }

    /* --- 6. Null / length-mismatch guards. */
    {
        size_t sl = RACCOONG_SIG_BYTES;
        u_assert_int_eq((int)thrc_sign_with_random(NULL, RACCOONG_SK_BYTES,
                                                    kRaccoongSignMsg,
                                                    RACCOONG_SIGN_MSG_LEN,
                                                    kRaccoongSignMasterRandom,
                                                    sig, &sl), 0);
        sl = RACCOONG_SIG_BYTES;
        u_assert_int_eq((int)thrc_sign_with_random(sk, RACCOONG_SK_BYTES,
                                                    kRaccoongSignMsg,
                                                    RACCOONG_SIGN_MSG_LEN,
                                                    NULL,
                                                    sig, &sl), 0);
        sl = RACCOONG_SIG_BYTES - 1; /* too small */
        u_assert_int_eq((int)thrc_sign_with_random(sk, RACCOONG_SK_BYTES,
                                                    kRaccoongSignMsg,
                                                    RACCOONG_SIGN_MSG_LEN,
                                                    kRaccoongSignMasterRandom,
                                                    sig, &sl), 0);

        u_assert_int_eq((int)thrc_verify(NULL, RACCOONG_PK_BYTES,
                                          kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                          sig, RACCOONG_SIG_BYTES), 0);
        u_assert_int_eq((int)thrc_verify(pk, RACCOONG_PK_BYTES,
                                          kRaccoongSignMsg, RACCOONG_SIGN_MSG_LEN,
                                          sig, RACCOONG_SIG_BYTES - 1), 0);
    }

    free(sig);
    free(pk);
    free(sk);
}
