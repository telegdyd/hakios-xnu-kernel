/*
 * shims_ioaes.c — Native IOAES device-key emulation (T1.3).
 *
 * Ports ipatool internal/sap/machine/ioaes.go using CommonCrypto.
 */
#include "sapd_shims.h"

#include <CommonCrypto/CommonCryptor.h>
#include <stdint.h>
#include <string.h>

#define SAPD_COMMERCE_AES_HANDLE 0x89cu
#define SAPD_AES_BLOCK_SIZE      16u

int sapd_emulate_ioaes(const uint8_t *source, size_t source_len,
                       const uint8_t *iv, size_t iv_len,
                       uint32_t operation,
                       const uint8_t *key_data, size_t key_data_len,
                       uint8_t *destination, size_t dest_cap,
                       uint8_t *out_iv) {
    if (!source || !iv || !key_data || !destination || !out_iv) {
        return -1;
    }
    if (source_len == 0 || (source_len % SAPD_AES_BLOCK_SIZE) != 0) {
        return -1;
    }
    if (iv_len != SAPD_AES_BLOCK_SIZE || key_data_len != 40 || dest_cap < source_len) {
        return -1;
    }

    uint32_t handle = 0;
    memcpy(&handle, key_data + 36, sizeof(handle));
    if (handle != SAPD_COMMERCE_AES_HANDLE) {
        return -2;
    }

    uint8_t zero_key[SAPD_AES_BLOCK_SIZE];
    memset(zero_key, 0, sizeof(zero_key));

    CCOperation cc_op;
    if (operation == 0) {
        cc_op = kCCEncrypt;
    } else if (operation == 1) {
        cc_op = kCCDecrypt;
        memcpy(out_iv, source + (source_len - SAPD_AES_BLOCK_SIZE), SAPD_AES_BLOCK_SIZE);
    } else {
        return -3;
    }

    size_t moved = 0;
    CCCryptorStatus status = CCCrypt(cc_op,
                                     kCCAlgorithmAES,
                                     0, /* raw CBC, no padding */
                                     zero_key,
                                     sizeof(zero_key),
                                     iv,
                                     source,
                                     source_len,
                                     destination,
                                     dest_cap,
                                     &moved);
    if (status != kCCSuccess || moved != source_len) {
        return -4;
    }

    if (operation == 0) {
        memcpy(out_iv, destination + (source_len - SAPD_AES_BLOCK_SIZE), SAPD_AES_BLOCK_SIZE);
    }

    return 0;
}
