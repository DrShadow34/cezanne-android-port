/*
 * cezanne-btaddr: give a Bluetooth controller its public address through
 * the kernel's management interface (what `btmgmt public-addr` does).
 *
 * The CONNSYS firmware boots with a placeholder address, so bt_drv_6885
 * registers hci0 with HCI_QUIRK_INVALID_BDADDR and the kernel keeps it
 * "unconfigured" (not in mgmt's index list, invisible to the Bluetooth HAL)
 * until a public address is set. The kernel then programs it with the
 * driver's set_bdaddr on every power on, also for the HAL's user channel.
 *
 * usage: cezanne-btaddr <hci index> <XX:XX:XX:XX:XX:XX>
 * Waits up to 20 s for the controller to finish its setup.
 */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define BTPROTO_HCI 1
#define HCI_DEV_NONE 0xffff
#define HCI_CHANNEL_CONTROL 3

#define MGMT_OP_READ_CONFIG_INFO 0x0037
#define MGMT_OP_SET_PUBLIC_ADDRESS 0x0039
#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002
#define MGMT_STATUS_INVALID_INDEX 0x11
#define MGMT_OPTION_PUBLIC_ADDRESS 0x00000002

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

/* mgmt packets are little-endian, as is the host */
struct mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

struct mgmt_rp_read_config_info {
	uint16_t manufacturer;
	uint32_t supported_options;
	uint32_t missing_options;
} __attribute__((packed));

/* send a command, wait for its Command Complete / Status: the mgmt status,
 * or -1 on a socket error or timeout; reply data copied to rp */
static int mgmt_cmd(int fd, uint16_t op, uint16_t index, const void *data,
		    uint16_t len, void *rp, size_t rp_len)
{
	uint8_t buf[512];
	struct mgmt_hdr *h = (struct mgmt_hdr *)buf;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	ssize_t n;

	h->opcode = op;
	h->index = index;
	h->len = len;
	memcpy(buf + sizeof(*h), data, len);
	/* a command answered with a status only (invalid index while hci0 is
	 * still in setup) returns 0, not the length: only < 0 is an error */
	if (write(fd, buf, sizeof(*h) + len) < 0) {
		perror("cezanne-btaddr: write");
		return -1;
	}
	for (;;) {
		if (poll(&p, 1, 2000) <= 0) {
			fprintf(stderr, "cezanne-btaddr: no reply to 0x%04x\n", op);
			return -1;
		}
		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			perror("cezanne-btaddr: read");
			return -1;
		}
		/* event: header, then opcode (2) + status (1) [+ data] */
		if (n < (ssize_t)sizeof(*h) + 3 || h->index != index ||
		    (h->opcode != MGMT_EV_CMD_COMPLETE &&
		     h->opcode != MGMT_EV_CMD_STATUS))
			continue;
		if (*(uint16_t *)(buf + sizeof(*h)) != op)
			continue;
		n -= sizeof(*h) + 3;
		if (rp)
			memcpy(rp, buf + sizeof(*h) + 3,
			       (size_t)n < rp_len ? (size_t)n : rp_len);
		return buf[sizeof(*h) + 2];
	}
}

int main(int argc, char **argv)
{
	struct sockaddr_hci a = {
		.hci_family = AF_BLUETOOTH,
		.hci_dev = HCI_DEV_NONE,
		.hci_channel = HCI_CHANNEL_CONTROL,
	};
	struct mgmt_rp_read_config_info info;
	unsigned int b[6];
	uint8_t bdaddr[6];
	uint16_t index;
	int fd, st, i;

	if (argc != 3 || sscanf(argv[2], "%2x:%2x:%2x:%2x:%2x:%2x", &b[0],
				&b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
		fprintf(stderr, "usage: cezanne-btaddr <hci index> <XX:XX:XX:XX:XX:XX>\n");
		return 2;
	}
	index = (uint16_t)atoi(argv[1]);
	/* bdaddr_t is stored least significant byte first */
	for (i = 0; i < 6; i++)
		bdaddr[i] = (uint8_t)b[5 - i];

	fd = socket(PF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		perror("cezanne-btaddr: mgmt socket");
		return 1;
	}

	/* invalid index until hci<index> is registered and its setup (power
	 * on, firmware download) has finished */
	for (i = 0;; i++) {
		memset(&info, 0, sizeof(info));
		st = mgmt_cmd(fd, MGMT_OP_READ_CONFIG_INFO, index, NULL, 0,
			      &info, sizeof(info));
		if (st == 0)
			break;
		if (st != MGMT_STATUS_INVALID_INDEX || i == 200) {
			fprintf(stderr, "cezanne-btaddr: hci%u: no configuration info (status %d)\n",
				index, st);
			return 1;
		}
		nanosleep(&(struct timespec){ .tv_nsec = 100000000 }, NULL);
	}
	if (!(info.supported_options & MGMT_OPTION_PUBLIC_ADDRESS)) {
		fprintf(stderr, "cezanne-btaddr: hci%u cannot set its address\n", index);
		return 1;
	}
	if (!(info.missing_options & MGMT_OPTION_PUBLIC_ADDRESS)) {
		printf("hci%u: already configured\n", index);
		return 0;
	}

	st = mgmt_cmd(fd, MGMT_OP_SET_PUBLIC_ADDRESS, index, bdaddr,
		      sizeof(bdaddr), NULL, 0);
	if (st != 0) {
		fprintf(stderr, "cezanne-btaddr: hci%u: setting %s failed (status %d)\n",
			index, argv[2], st);
		return 1;
	}
	printf("hci%u: public address %s\n", index, argv[2]);
	close(fd);
	return 0;
}
