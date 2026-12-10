/*
 * Minimal client for the Microtrust TEE's GlobalPlatform interface,
 * /dev/isee_tee0: the Linux TEE subsystem ABI (Linaro's tee.h, as the
 * cezanne_teei driver's common/include/tee.h) plus TEE_IOC_SET_HOSTNAME,
 * which names the client context (MIUI's libTEECommon passes the name given
 * to TEEC_InitializeContext). Own code, from the driver's ioctl ABI.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct tee_client {
	int fd;		/* /dev/isee_tee0 */
	int shm_fd;	/* one shared buffer, mapped at shm */
	int shm_id;
	void *shm;
	size_t shm_size;
	uint32_t session;
	int has_session;
};

/* uuid: the TA's 16 octets in RFC 4122 order (as its file name in /vendor/thh/ta) */
int tee_client_open(struct tee_client *c, const char *hostname, const uint8_t uuid[16],
		    size_t shm_size);
/* command with the whole shared buffer as one in/out memref; returns the
 * TA's result (0 = TEEC_SUCCESS) or -errno for the ioctl */
int tee_client_invoke(struct tee_client *c, uint32_t cmd);
void tee_client_close(struct tee_client *c);

#ifdef __cplusplus
}
#endif
