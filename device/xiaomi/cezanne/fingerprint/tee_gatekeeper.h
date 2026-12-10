/*
 * The Microtrust Gatekeeper TA (c1882f2d-885e-4e13-a8c8-e2622461b2fa) as
 * MIUI's gatekeeper.beanpod.so drives it (interoperability, own code): one
 * command, 0x51, on a 4 KiB shared buffer with packed requests:
 *   enroll  u8 1, u32 uid, u32 current handle length (0 or 0x3a), u32
 *           current password length, u32 new password length, then the three
 *           -> u32 status, u32 handle length, (+0xc) the 0x3a-byte handle
 *   verify  u8 2, u32 uid, u64 challenge, u32 0x3a, u32 password length,
 *           (+0x15) handle, (+0x4f) password
 *           -> u32 status, u32 token length, u8 reenroll, (+0xd) the
 *           hw_auth_token_t (69 bytes), MAC'd with the TEE's key
 * status 0 ok, 1 bad parameter, 2 throttled (u32 retry ms), 4 wrong
 * password, 5 no such uid, 6 unknown command.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TEE_GK_HANDLE_LEN	0x3a
#define TEE_GK_TOKEN_LEN	69

/* handle: TEE_GK_HANDLE_LEN bytes out; returns the TA status or -errno */
int tee_gk_enroll(uint32_t uid, const uint8_t *password, size_t len, uint8_t *handle);
/* token: TEE_GK_TOKEN_LEN bytes out (hw_auth_token_t for the challenge) */
int tee_gk_verify(uint32_t uid, uint64_t challenge, const uint8_t *handle,
		  const uint8_t *password, size_t len, uint8_t *token);

#ifdef __cplusplus
}
#endif
