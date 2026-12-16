#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Software IOAESAccelerator provider for macOS 27.2.1 (26B131) on the Raspberry Pi 5.
 *
 * On Apple's virtual platform the stock AppleS8000AESAccelerator drives a hypervisor-emulated
 * "aes,s8000" engine. The Pi has no such engine, so no IOAESAccelerator service ever appears and
 * AppleImage4's kmod_expert_finalize() waits for one forever (IOKit never goes quiet).
 *
 * RavynPi5AESAccelerator is a real C++ subclass of IOAESAccelerator (IOCryptoAcceleratorFamily):
 * the family's own start(), command pool, special-key derivation, /dev/aes_0 and user client run
 * unchanged; only the engine (performImmediateAES / performAESQuantum) is software AES.
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::aes {

/* Creates the service object, attaches it to IOResources and starts it on its own thread
 * (IOAESAccelerator::start blocks until IOBSD is published, exactly as on Apple hardware). */
bool register_service() noexcept;

/* Single-block FIPS-197 AES-128 decrypt (reuses the software engine for WPA2 AES Key Unwrap). */
bool aes128_decrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;

/* FIPS-197 AES-128/192/256 ECB/CBC/CTR helpers over 16-byte-aligned buffers (used by host tests). */
bool crypt_ecb(const uint8_t *key, uint32_t bits, bool encrypt, const uint8_t *in, uint8_t *out,
               size_t len) noexcept;
bool crypt_cbc(const uint8_t *key, uint32_t bits, bool encrypt, uint8_t iv[16], const uint8_t *in,
               uint8_t *out, size_t len) noexcept;
bool crypt_ctr(const uint8_t *key, uint32_t bits, uint8_t ctr[16], const uint8_t *in, uint8_t *out,
               size_t len) noexcept;

} // namespace ravyn::aes
