#include "tee_client.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define TEE_IOC_MAGIC			0xa4
#define TEE_MAX_HOSTNAME_SIZE		16
#define TEE_IOCTL_LOGIN_PUBLIC		0
#define TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT	7

struct tee_ioctl_shm_alloc_data {
	uint64_t size;
	uint32_t flags;
	int32_t id;
};

struct tee_ioctl_buf_data {
	uint64_t buf_ptr;
	uint64_t buf_len;
};

struct tee_ioctl_param {
	uint64_t attr;
	uint64_t a;	/* memref: offset */
	uint64_t b;	/* memref: size */
	uint64_t c;	/* memref: shared memory id */
};

struct tee_ioctl_open_session_arg {
	uint8_t uuid[16];
	uint8_t clnt_uuid[16];
	uint32_t clnt_login;
	uint32_t cancel_id;
	uint32_t session;
	uint32_t ret;
	uint32_t ret_origin;
	uint32_t num_params;
};

struct tee_ioctl_invoke_arg {
	uint32_t func;
	uint32_t session;
	uint32_t cancel_id;
	uint32_t ret;
	uint32_t ret_origin;
	uint32_t num_params;
};

struct tee_ioctl_close_session_arg {
	uint32_t session;
};

struct tee_ioctl_set_hostname_arg {
	uint8_t hostname[TEE_MAX_HOSTNAME_SIZE];
};

#define TEE_IOC_SHM_ALLOC	_IOWR(TEE_IOC_MAGIC, 1, struct tee_ioctl_shm_alloc_data)
#define TEE_IOC_OPEN_SESSION	_IOR(TEE_IOC_MAGIC, 2, struct tee_ioctl_buf_data)
#define TEE_IOC_INVOKE		_IOR(TEE_IOC_MAGIC, 3, struct tee_ioctl_buf_data)
#define TEE_IOC_CLOSE_SESSION	_IOR(TEE_IOC_MAGIC, 5, struct tee_ioctl_close_session_arg)
#define TEE_IOC_SET_HOSTNAME	_IOR(TEE_IOC_MAGIC, 8, struct tee_ioctl_set_hostname_arg)

int tee_client_open(struct tee_client *c, const char *hostname, const uint8_t uuid[16],
		    size_t shm_size)
{
	struct tee_ioctl_set_hostname_arg host = { { 0 } };
	struct tee_ioctl_shm_alloc_data shm = { .size = shm_size };
	struct tee_ioctl_open_session_arg os = { { 0 } };
	struct tee_ioctl_buf_data buf = { (uintptr_t)&os, sizeof(os) };
	int ret;

	memset(c, 0, sizeof(*c));
	c->fd = c->shm_fd = -1;
	c->fd = open("/dev/isee_tee0", O_RDWR | O_CLOEXEC);
	if (c->fd < 0)
		return -errno;
	strncpy((char *)host.hostname, hostname, TEE_MAX_HOSTNAME_SIZE - 1);
	if (ioctl(c->fd, TEE_IOC_SET_HOSTNAME, &host))
		goto fail;
	c->shm_fd = ioctl(c->fd, TEE_IOC_SHM_ALLOC, &shm);
	if (c->shm_fd < 0)
		goto fail;
	c->shm_id = shm.id;
	c->shm_size = shm.size;
	c->shm = mmap(NULL, c->shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->shm_fd, 0);
	if (c->shm == MAP_FAILED) {
		c->shm = NULL;
		goto fail;
	}
	memcpy(os.uuid, uuid, 16);
	os.clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	if (ioctl(c->fd, TEE_IOC_OPEN_SESSION, &buf))
		goto fail;
	if (os.ret) {
		ret = os.ret;
		tee_client_close(c);
		return ret;
	}
	c->session = os.session;
	c->has_session = 1;
	return 0;
fail:
	ret = -errno;
	tee_client_close(c);
	return ret;
}

int tee_client_invoke(struct tee_client *c, uint32_t cmd)
{
	struct {
		struct tee_ioctl_invoke_arg arg;
		struct tee_ioctl_param params[1];
	} inv = { { 0 }, { { 0 } } };
	struct tee_ioctl_buf_data buf = { (uintptr_t)&inv, sizeof(inv) };

	inv.arg.func = cmd;
	inv.arg.session = c->session;
	inv.arg.num_params = 1;
	inv.params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	inv.params[0].a = 0;
	inv.params[0].b = c->shm_size;
	inv.params[0].c = c->shm_id;
	if (ioctl(c->fd, TEE_IOC_INVOKE, &buf))
		return -errno;
	return inv.arg.ret;
}

void tee_client_close(struct tee_client *c)
{
	if (c->has_session) {
		struct tee_ioctl_close_session_arg arg = { c->session };

		ioctl(c->fd, TEE_IOC_CLOSE_SESSION, &arg);
		c->has_session = 0;
	}
	if (c->shm)
		munmap(c->shm, c->shm_size);
	if (c->shm_fd >= 0)
		close(c->shm_fd);
	if (c->fd >= 0)
		close(c->fd);
	c->shm = NULL;
	c->fd = c->shm_fd = -1;
}
