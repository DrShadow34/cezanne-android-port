#include "tee_gatekeeper.h"

#include <errno.h>
#include <string.h>

#include "tee_client.h"

#define GK_CMD		0x51
#define GK_BUF		0x1000
#define GK_MAX_PW	99

static const uint8_t gk_uuid[16] = {
	0xc1, 0x88, 0x2f, 0x2d, 0x88, 0x5e, 0x4e, 0x13,
	0xa8, 0xc8, 0xe2, 0x62, 0x24, 0x61, 0xb2, 0xfa,
};

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* the request is in c->shm already; the TA's status, or -errno */
static int gk_call(struct tee_client *c)
{
	int ret = tee_client_invoke(c, GK_CMD);

	return ret < 0 ? ret : ret ? -EIO : (int)get32(c->shm);
}

int tee_gk_enroll(uint32_t uid, const uint8_t *password, size_t len, uint8_t *handle)
{
	struct tee_client c;
	uint8_t *b;
	int ret;

	if (!len || len > GK_MAX_PW)
		return -EINVAL;
	ret = tee_client_open(&c, "bta_loader", gk_uuid, GK_BUF);
	if (ret)
		return ret < 0 ? ret : -EIO;
	b = c.shm;
	memset(b, 0, GK_BUF);
	b[0] = 1;
	put32(b + 1, uid);
	put32(b + 0xd, len);
	memcpy(b + 0x15, password, len);
	ret = gk_call(&c);
	if (ret == 0) {
		if (get32(b + 4) != TEE_GK_HANDLE_LEN)
			ret = -EPROTO;
		else
			memcpy(handle, b + 0xc, TEE_GK_HANDLE_LEN);
	}
	tee_client_close(&c);
	return ret;
}

int tee_gk_verify(uint32_t uid, uint64_t challenge, const uint8_t *handle,
		  const uint8_t *password, size_t len, uint8_t *token)
{
	struct tee_client c;
	uint8_t *b;
	int ret;

	if (!len || len > GK_MAX_PW)
		return -EINVAL;
	ret = tee_client_open(&c, "bta_loader", gk_uuid, GK_BUF);
	if (ret)
		return ret < 0 ? ret : -EIO;
	b = c.shm;
	memset(b, 0, GK_BUF);
	b[0] = 2;
	put32(b + 1, uid);
	memcpy(b + 5, &challenge, 8);
	put32(b + 0xd, TEE_GK_HANDLE_LEN);
	put32(b + 0x11, len);
	memcpy(b + 0x15, handle, TEE_GK_HANDLE_LEN);
	memcpy(b + 0x4f, password, len);
	ret = gk_call(&c);
	if (ret == 0) {
		if (get32(b + 4) != TEE_GK_TOKEN_LEN)
			ret = -EPROTO;
		else
			memcpy(token, b + 0xd, TEE_GK_TOKEN_LEN);
	}
	tee_client_close(&c);
	return ret;
}
