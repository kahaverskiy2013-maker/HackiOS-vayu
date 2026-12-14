/*
 * /dev/vayu-voice ABI and kernel entry points for QMI Voice (service 0x09) on vayu.
 */
#ifndef _SYS_VAYU_VOICE_H_
#define _SYS_VAYU_VOICE_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define VAYU_VOICE_VERSION      1
#define VAYU_VOICE_NUMBER_MAX   32

/* QMI Voice call_type (qmi-enums-voice.h) */
#define VAYU_VOICE_CALL_VOICE       0x00
#define VAYU_VOICE_CALL_EMERGENCY   0x09

/* QMI Voice call_state */
#define VAYU_VOICE_STATE_NONE           0x00
#define VAYU_VOICE_STATE_ORIGINATING    0x01
#define VAYU_VOICE_STATE_INCOMING       0x02
#define VAYU_VOICE_STATE_CONVERSATION   0x03
#define VAYU_VOICE_STATE_CC_IN_PROGRESS 0x04
#define VAYU_VOICE_STATE_ALERTING       0x05
#define VAYU_VOICE_STATE_HOLD           0x06
#define VAYU_VOICE_STATE_WAITING        0x07
#define VAYU_VOICE_STATE_DISCONNECTING  0x08
#define VAYU_VOICE_STATE_END            0x09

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
	uint8_t  call_type;     /* 0 = voice, 9 = emergency */
	uint8_t  call_id;       /* out: assigned call_id */
	uint16_t qmi_error;     /* out: QMI error code */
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
#define VAYU_VOICE_IOC_REFRESH     _IO('V', 5)
#define VAYU_VOICE_IOC_SET_PROFILE _IOW('V', 6, uint32_t)

#ifdef KERNEL
struct vayu_qrtr;
struct vayu_glink;
struct vayu_glink_channel;
void vayu_voice_apr_input(void *context, const uint8_t *data, uint32_t length);
int vayu_voice_start(struct vayu_qrtr *q, struct vayu_glink *g, struct vayu_glink_channel *apr_ch);
void vayu_voice_stop(void);
#endif

#endif /* _SYS_VAYU_VOICE_H_ */
