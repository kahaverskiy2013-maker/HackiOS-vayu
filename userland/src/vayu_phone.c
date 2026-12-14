/*
 * vayu_phone: CLI utility for /dev/vayu-voice, /dev/vayu-cell, and /dev/vayu-sms on HackiOS vayu.
 *
 * Usage:
 *   vayu_phone status
 *   vayu_phone dial <number> [emergency]
 *   vayu_phone answer [call_id]
 *   vayu_phone hangup [call_id]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VAYU_VOICE_NUMBER_MAX   32
#define VAYU_VOICE_CALL_VOICE       0x00
#define VAYU_VOICE_CALL_EMERGENCY   0x09

struct vayu_voice_status {
	uint32_t version;
	uint32_t service_up;
	uint32_t call_count;
	uint8_t  call_id;
	uint8_t  call_state;
	uint8_t  call_type;
	uint8_t  direction;
	uint16_t last_qmi_result;
	uint16_t last_qmi_error;
	char     number[VAYU_VOICE_NUMBER_MAX];
};

struct vayu_voice_dial {
	char     number[VAYU_VOICE_NUMBER_MAX];
	uint8_t  call_type;
	uint8_t  call_id;
	uint16_t qmi_error;
};

struct vayu_voice_call_op {
	uint8_t  call_id;
	uint8_t  reserved;
	uint16_t qmi_error;
};

#define VAYU_VOICE_IOC_STATUS   _IOR('V', 1, struct vayu_voice_status)
#define VAYU_VOICE_IOC_DIAL     _IOWR('V', 2, struct vayu_voice_dial)
#define VAYU_VOICE_IOC_END      _IOWR('V', 3, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_ANSWER   _IOWR('V', 4, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_REFRESH  _IO('V', 5)

static const char *
state_name(uint8_t s)
{
	switch (s) {
	case 0: return "NONE";
	case 1: return "ORIGINATING";
	case 2: return "INCOMING";
	case 3: return "CONVERSATION";
	case 4: return "CC_IN_PROGRESS";
	case 5: return "ALERTING";
	case 6: return "HOLD";
	case 7: return "WAITING";
	case 8: return "DISCONNECTING";
	case 9: return "END";
	default: return "UNKNOWN";
	}
}

int
main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "vayu_phone: cannot open /dev/vayu-voice: %s\n", strerror(errno));
		return 1;
	}

	if (strcmp(cmd, "status") == 0) {
		struct vayu_voice_status st;
		(void)ioctl(fd, VAYU_VOICE_IOC_REFRESH);
		if (ioctl(fd, VAYU_VOICE_IOC_STATUS, &st) < 0) {
			fprintf(stderr, "vayu_phone: STATUS failed: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		printf("voice: service_up=%u calls=%u call_id=%u state=%s(%u) type=%u last_err=%u number='%s'\n",
		    st.service_up, st.call_count, st.call_id, state_name(st.call_state),
		    st.call_state, st.call_type, st.last_qmi_error, st.number);
	} else if (strcmp(cmd, "dial") == 0) {
		if (argc < 3) {
			fprintf(stderr, "usage: vayu_phone dial <number> [emergency]\n");
			close(fd);
			return 2;
		}
		struct vayu_voice_dial req;
		memset(&req, 0, sizeof(req));
		strncpy(req.number, argv[2], sizeof(req.number) - 1);
		req.call_type = (argc >= 4 && strcmp(argv[3], "emergency") == 0)
		    ? VAYU_VOICE_CALL_EMERGENCY : VAYU_VOICE_CALL_VOICE;
		if (ioctl(fd, VAYU_VOICE_IOC_DIAL, &req) < 0) {
			fprintf(stderr, "vayu_phone: DIAL failed: %s (qmi_error=%u)\n", strerror(errno), req.qmi_error);
			close(fd);
			return 1;
		}
		printf("dial OK: call_id=%u type=%u qmi_error=%u\n", req.call_id, req.call_type, req.qmi_error);
	} else if (strcmp(cmd, "hangup") == 0 || strcmp(cmd, "end") == 0) {
		struct vayu_voice_call_op op = { .call_id = (uint8_t)(argc >= 3 ? atoi(argv[2]) : 1) };
		if (ioctl(fd, VAYU_VOICE_IOC_END, &op) < 0) {
			fprintf(stderr, "vayu_phone: END failed: %s (qmi_error=%u)\n", strerror(errno), op.qmi_error);
			close(fd);
			return 1;
		}
		printf("hangup OK: call_id=%u\n", op.call_id);
	} else if (strcmp(cmd, "answer") == 0) {
		struct vayu_voice_call_op op = { .call_id = (uint8_t)(argc >= 3 ? atoi(argv[2]) : 1) };
		if (ioctl(fd, VAYU_VOICE_IOC_ANSWER, &op) < 0) {
			fprintf(stderr, "vayu_phone: ANSWER failed: %s (qmi_error=%u)\n", strerror(errno), op.qmi_error);
			close(fd);
			return 1;
		}
		printf("answer OK: call_id=%u\n", op.call_id);
	} else {
		fprintf(stderr, "usage: vayu_phone [status | dial <num> [emergency] | answer [id] | hangup [id]]\n");
		close(fd);
		return 2;
	}
	close(fd);
	return 0;
}
