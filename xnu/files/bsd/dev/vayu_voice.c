/*
 * QMI Voice (service 0x09) client and /dev/vayu-voice for POCO X3 Pro (vayu, SM8150-AC).
 *
 * Connects to the modem's QMI Voice service over QRTR (node 0, service 0x09) and exposes
 * /dev/vayu-voice (0666) for status inspection, dialing (including emergency 112/911),
 * answering, and ending calls. Never auto-dials on boot; only queries GET_ALL_CALL_INFO
 * (0x002F) on startup to verify the service responds.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.qmi.h>
#include <sys/hakios.qrtr.h>
#include <sys/ioctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vayu_cell_qmi.h>
#include <sys/vayu_modem.h>
#include <sys/vayu_pas.h>
#include <sys/vayu_voice.h>

extern kern_return_t thread_terminate(thread_t thread);

extern void loader_log_putc(char c);

#define QMI_VOICE_SERVICE               0x09
#define QMI_VOICE_DIAL_CALL             0x0020
#define QMI_VOICE_END_CALL              0x0021
#define QMI_VOICE_ANSWER_CALL           0x0022
#define QMI_VOICE_ALL_CALL_STATUS_IND   0x002E
#define QMI_VOICE_GET_ALL_CALL_INFO     0x002F
#define VAYU_VOICE_TIMEOUT_MS           10000

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

extern bool vayu_audio_apr_cmd(uint8_t service, uint16_t port, uint32_t opcode,
    const void *payload, uint32_t length, uint32_t *rx_opcode,
    uint32_t *rx_w0, uint32_t *rx_w1, uint16_t *rx_port);
extern bool vayu_audio_ensure_rx_port(void);
extern void vayu_audio_voice_set(bool on);
extern void vayu_audio_voice_set_volume(uint32_t pct);

static LCK_GRP_DECLARE(voice_lock_group, "vayu-voice");
static LCK_MTX_DECLARE(voice_lock, &voice_lock_group);

static struct {
	bool started;
	bool running;
	bool stop;
	bool dev_made;
	bool service_up;
	uint32_t node;
	uint32_t port;
	uint32_t version;
	struct qmi_handle qmi;
	bool qmi_up;
	struct vayu_glink *glink;
	struct vayu_glink_channel *apr_ch;
	bool use_adsp_apr;
	bool apr_rx_done;
	uint32_t apr_rx_opcode;
	uint32_t apr_rx_status;
	uint16_t apr_rx_src_port;
	uint32_t apr_token;
	uint16_t mvm_handle;
	uint16_t cvs_handle;
	uint16_t cvp_handle;
	bool audio_active;
	uint32_t audio_profile;
	struct vayu_voice_status status;
} voice;

/* Minimal Qualcomm APR header (20 bytes) for apr_voice_svc (MVM=0x0a, CVS=0x06, CVP=0x05 on MODEM=0x03). */
struct apr_voice_hdr {
	uint8_t  hdr_field;     /* (version=0) | ((hdr_size/4) << 4) = 0x50 */
	uint8_t  pkt_type;      /* 0x02 = SEQCMD */
	uint16_t pkt_size;
	uint8_t  src_svc;       /* 0x0a MVM client */
	uint8_t  src_domain;    /* 0x05 APPS */
	uint16_t src_port;
	uint8_t  dst_svc;       /* 0x0a MVM, 0x06 CVS, 0x05 CVP */
	uint8_t  dst_domain;    /* 0x03 MODEM */
	uint16_t dst_port;
	uint32_t token;
	uint32_t opcode;
} __attribute__((packed));

#define APR_DOMAIN_MODEM    0x03
#define APR_DOMAIN_APPS     0x05
#define APR_SVC_CVP         0x05
#define APR_SVC_CVS         0x06
#define APR_SVC_MVM         0x0a
#define APR_SVC_ADSP_MVM    0x09
#define APR_SVC_ADSP_CVS    0x0a
#define APR_SVC_ADSP_CVP    0x0b
#define VOICE_MVM_SVC()     (voice.use_adsp_apr ? APR_SVC_ADSP_MVM : APR_SVC_MVM)
#define VOICE_CVS_SVC()     (voice.use_adsp_apr ? APR_SVC_ADSP_CVS : APR_SVC_CVS)
#define VOICE_CVP_SVC()     (voice.use_adsp_apr ? APR_SVC_ADSP_CVP : APR_SVC_CVP)
#define APR_BASIC_RSP            0x000110E8u
#define VSS_ICOMMON_DESTROY      0x0001003Cu /* APRV2_IBASIC_CMD_DESTROY_SESSION */
#define VSS_IMVM_CREATE_FULL     0x000110FEu /* VSS_IMVM_CMD_CREATE_FULL_CONTROL_SESSION */
#define VSS_IMVM_CREATE_CTL      0x000110FFu /* VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION */
#define VSS_IMVM_ATTACH_STREAM   0x0001123Cu /* VSS_IMVM_CMD_ATTACH_STREAM */
#define VSS_IMVM_DETACH_STREAM   0x0001123Du /* VSS_IMVM_CMD_DETACH_STREAM */
#define VSS_IMVM_ATTACH_VP       0x0001123Eu /* VSS_IMVM_CMD_ATTACH_VOCPROC */
#define VSS_IMVM_DETACH_VP       0x0001123Fu /* VSS_IMVM_CMD_DETACH_VOCPROC */
#define VSS_IMVM_START_V         0x00011190u /* VSS_IMVM_CMD_START_VOICE */
#define VSS_IMVM_STOP_V          0x00011192u /* VSS_IMVM_CMD_STOP_VOICE */
#define VSS_IMVM_DUAL_CONTROL    0x00011327u /* VSS_IMVM_CMD_SET_POLICY_DUAL_CONTROL */
#define VSS_IMVM_SET_CAL_NET     0x0001137Au /* VSS_IMVM_CMD_SET_CAL_NETWORK */
#define VSS_ISTREAM_CREATE_CTL   0x00011140u /* VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION */
#define VSS_ICVP_CREATE_V1       0x000100C3u /* VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION */
#define VSS_ICVP_CREATE_V2       0x000112BFu /* VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2 */
#define VSS_ICVP_CREATE_V3       0x00013169u /* VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V3 */
#define VSS_ICVP_TOPOLOGY_COMMIT 0x00013198u /* VSS_IVOCPROC_CMD_TOPOLOGY_COMMIT */
#define VSS_ICVP_SET_DEV_CH      0x00013199u /* VSS_IVOCPROC_CMD_TOPOLOGY_SET_DEV_CHANNELS */
#define VSS_ICVP_SET_PARAM_V2    0x0001133Du /* VSS_ICOMMON_CMD_SET_PARAM_V2 */
#define VSS_ICVP_SET_PARAM_V3    0x00013245u /* VSS_ICOMMON_CMD_SET_PARAM_V3 */
#define VSS_ICVP_ENABLE          0x000100C6u /* VSS_IVOCPROC_CMD_ENABLE */
#define VSS_ICVP_DISABLE         0x000110E1u /* VSS_IVOCPROC_CMD_DISABLE */
#define VSS_IVOL_SET_STEP        0x000112C2u /* VSS_IVOLUME_CMD_SET_STEP */
#define VSS_IVOL_MUTE_V2         0x0001138Bu /* VSS_IVOLUME_CMD_MUTE_V2 */
#define AUDPROC_MODULE_ID_MFC    0x00010912u
#define AUDPROC_CHMIXER_COEFF    0x00010342u
#define AUDPROC_MFC_OUT_MEDIA    0x00010913u
#define VSS_MODULE_CVD_GENERIC   0x0001316Eu
#define VSS_PARAM_TX_CH_INFO     0x0001328Eu /* VSS_PARAM_VOCPROC_TX_CHANNEL_INFO */
#define VSS_PARAM_RX_CH_INFO     0x0001328Fu /* VSS_PARAM_VOCPROC_RX_CHANNEL_INFO */
#define VSS_PARAM_EC_REF_CH_INFO 0x00013290u /* VSS_PARAM_VOCPROC_EC_REF_CHANNEL_INFO */
#define VSS_PARAM_TX_EP_MEDIA    0x00013253u /* VSS_PARAM_TX_PORT_ENDPOINT_MEDIA_INFO */
#define VSS_PARAM_RX_EP_MEDIA    0x00013254u /* VSS_PARAM_RX_PORT_ENDPOINT_MEDIA_INFO */
#define VSS_TOPO_NONE            0x00010F70u /* VSS_IVOCPROC_TOPOLOGY_ID_NONE */
#define VSS_TOPO_RX_DEFAULT      0x00010F77u /* VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT */
#define VSS_TOPO_TX_SM_ECNS_V2   0x00010F89u /* VSS_IVOCPROC_TOPOLOGY_ID_TX_SM_ECNS_V2 */
#define VSS_CAL_NET_NONE         0x0001135Eu /* VSS_ICOMMON_CAL_NETWORK_ID_NONE */
#define VSS_MODE_EC_INT_MIXING   0x00010F7Cu /* VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING */
#define VAYU_AFE_RX_PORT         0x1006u     /* AFE_PORT_ID_QUATERNARY_MI2S_RX (speaker/earpiece) */
#define VAYU_AFE_TX_PORT         0x4001u     /* AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_TX (handset mic) */

struct vss_cvp_create_v1 {
	uint16_t direction;
	uint16_t tx_port_id;
	uint32_t tx_topology_id;
	uint16_t rx_port_id;
	uint32_t rx_topology_id;
	uint32_t network_id;
} __attribute__((packed));

struct vss_cvp_create_v2 {
	uint16_t direction;
	uint16_t tx_port_id;
	uint32_t tx_topology_id;
	uint16_t rx_port_id;
	uint32_t rx_topology_id;
	uint32_t profile_id;
	char     session_name[20];
} __attribute__((packed));

struct vss_cvp_create_v3 {
	uint16_t direction;       /* 2 = TX+RX, 1 = RX */
	uint16_t tx_port_id;
	uint32_t tx_topology_id;  /* 0x00010F70 = NONE */
	uint16_t rx_port_id;
	uint32_t rx_topology_id;  /* 0x00010F77 = RX_DEFAULT */
	uint32_t profile_id;      /* 0x0001135E = CAL_NETWORK_ID_NONE */
	uint32_t vocproc_mode;    /* 0x00010F7C = EC_INT_MIXING */
	uint16_t ec_ref_port_id;  /* 0xFFFF = NONE */
	char     session_name[20];
} __attribute__((packed));

struct vss_cvp_set_ch_info_v2 {
	uint32_t mem_handle;
	uint64_t mem_address;
	uint32_t mem_size;        /* 52 = sizeof(param_data) */
	uint32_t module_id;       /* VSS_MODULE_CVD_GENERIC */
	uint32_t param_id;        /* VSS_PARAM_{RX,TX}_CH_INFO */
	uint16_t param_size;      /* 40 */
	uint16_t reserved;
	uint32_t num_channels;
	uint32_t bits_per_sample;
	uint8_t  channel_mapping[32];
} __attribute__((packed));

struct vss_cvp_set_ep_media_v3 {
	uint32_t mem_handle;
	uint64_t mem_address;
	uint32_t payload_size;    /* 60 = 16 + 44 */
	uint32_t module_id;       /* VSS_MODULE_CVD_GENERIC */
	uint16_t instance_id;     /* 0 */
	uint16_t reserved;
	uint32_t param_id;        /* VSS_PARAM_{RX,TX}_EP_MEDIA */
	uint32_t param_size;      /* 44 */
	uint32_t port_id;
	uint16_t num_channels;
	uint16_t bits_per_sample;
	uint32_t sample_rate;
	uint8_t  channel_mapping[32];
} __attribute__((packed));

struct vss_cvp_set_ep_media_v2 {
	uint32_t mem_handle;
	uint64_t mem_address;
	uint32_t payload_size;    /* 56 = 12 + 44 */
	uint32_t module_id;       /* VSS_MODULE_CVD_GENERIC */
	uint32_t param_id;        /* VSS_PARAM_{RX,TX}_EP_MEDIA */
	uint16_t param_size;      /* 44 */
	uint16_t reserved;
	uint32_t port_id;
	uint16_t num_channels;
	uint16_t bits_per_sample;
	uint32_t sample_rate;
	uint8_t  channel_mapping[32];
} __attribute__((packed));

struct vss_cvp_set_ch_mixer_v2 {
	uint32_t mem_handle;
	uint64_t mem_address;
	uint32_t mem_size;        /* 32 = 12 + 20 */
	uint32_t module_id;       /* AUDPROC_MODULE_ID_MFC */
	uint32_t param_id;        /* AUDPROC_CHMIXER_COEFF */
	uint16_t param_size;      /* 20 */
	uint16_t reserved;
	uint32_t index;           /* 0 */
	uint16_t num_out_ch;      /* 2 */
	uint16_t num_in_ch;       /* 1 */
	uint16_t out_ch_map[2];   /* { 1, 2 } */
	uint16_t in_ch_map[1];    /* { 1 } */
	uint16_t weight[2];       /* { 0x4000, 0x4000 } */
	uint16_t pad;
} __attribute__((packed));

struct vss_cvp_set_mfc_cfg_v2 {
	uint32_t mem_handle;
	uint64_t mem_address;
	uint32_t mem_size;        /* 84 = 12 + 72 */
	uint32_t module_id;       /* AUDPROC_MODULE_ID_MFC */
	uint32_t param_id;        /* AUDPROC_MFC_OUT_MEDIA */
	uint16_t param_size;      /* 72 */
	uint16_t reserved;
	uint32_t sample_rate;     /* 48000 */
	uint16_t bits_per_sample; /* 16 */
	uint16_t num_channels;    /* 2 */
	uint16_t channel_type[32];/* { 1, 2, ... } */
} __attribute__((packed));

struct vss_vol_set_step {
	uint16_t direction;       /* 1 = RX */
	uint32_t value;
	uint16_t ramp_duration_ms;
} __attribute__((packed));

struct vss_vol_mute_v2 {
	uint16_t direction;       /* 0 = TX, 1 = RX */
	uint16_t mute_flag;       /* 0 = OFF */
	uint16_t ramp_duration_ms;
} __attribute__((packed));

void
vayu_voice_apr_input(void *context __unused, const uint8_t *data, uint32_t length)
{
	if (length < sizeof(struct apr_voice_hdr)) return;
	struct apr_voice_hdr hdr;
	memcpy(&hdr, data, sizeof(hdr));
	uint32_t hlen = ((hdr.hdr_field >> 4) & 0xfu) * 4u;
	if (hlen < sizeof(hdr) || hlen > length) hlen = (uint32_t)sizeof(hdr);
	uint32_t status = 0, rsp_op = 0;
	if (hdr.opcode == APR_BASIC_RSP && length >= hlen + 8) {
		memcpy(&rsp_op, data + hlen, 4);
		memcpy(&status, data + hlen + 4, 4);
	}
	lck_mtx_lock(&voice_lock);
	voice.apr_rx_opcode = hdr.opcode;
	voice.apr_rx_status = status;
	voice.apr_rx_src_port = hdr.src_port;
	voice.apr_rx_done = true;
	lck_mtx_unlock(&voice_lock);
	say("vayu-voice: APR rx src %#x:%#x port %#x opcode %#x (hlen %u rsp_op %#x status %#x len %u)\n",
	    hdr.src_domain, hdr.src_svc, hdr.src_port, hdr.opcode, hlen, rsp_op, status, length);
}

static bool
voice_apr_send(uint8_t dst_svc, uint16_t dst_port, uint32_t opcode, const void *payload, uint16_t plen)
{
	if (voice.use_adsp_apr) {
		uint32_t rx_op = 0, w0 = 0, w1 = 0;
		uint16_t rx_port = 0;
		if (!vayu_audio_apr_cmd(dst_svc, dst_port, opcode, payload, plen, &rx_op, &w0, &w1, &rx_port)) {
			return false;
		}
		lck_mtx_lock(&voice_lock);
		voice.apr_rx_opcode = rx_op;
		voice.apr_rx_status = (rx_op == APR_BASIC_RSP) ? w1 : 0;
		voice.apr_rx_src_port = rx_port;
		voice.apr_rx_done = true;
		lck_mtx_unlock(&voice_lock);
		say("vayu-voice: ADSP APR rx svc %#x port %#x opcode %#x (w0 %#x status %#x)\n",
		    dst_svc, rx_port, rx_op, w0, voice.apr_rx_status);
		return true;
	}
	uint8_t buf[128];
	struct apr_voice_hdr hdr;
	if (voice.glink == NULL || voice.apr_ch == NULL || !voice.apr_ch->open) return false;
	if (sizeof(hdr) + plen > sizeof(buf)) return false;

	lck_mtx_lock(&voice_lock);
	voice.apr_rx_done = false;
	uint32_t tok = ++voice.apr_token;
	lck_mtx_unlock(&voice_lock);

	memset(&hdr, 0, sizeof(hdr));
	hdr.hdr_field = 0x50; /* ver 0, hdr_size 20 (5 words) */
	hdr.pkt_type = 0x02;  /* APR_MSG_TYPE_SEQ_CMD */
	hdr.pkt_size = (uint16_t)(sizeof(hdr) + plen);
	hdr.src_svc = dst_svc;
	hdr.src_domain = APR_DOMAIN_APPS;
	hdr.src_port = 0x0001;
	hdr.dst_svc = dst_svc;
	hdr.dst_domain = APR_DOMAIN_MODEM;
	hdr.dst_port = dst_port;
	hdr.token = tok;
	hdr.opcode = opcode;
	memcpy(buf, &hdr, sizeof(hdr));
	if (plen > 0 && payload != NULL) memcpy(buf + sizeof(hdr), payload, plen);
	if (vayu_glink_send(voice.glink, voice.apr_ch, buf, (uint32_t)(sizeof(hdr) + plen)) != 0) return false;
	for (unsigned ms = 0; ms < 2000; ms += 20) {
		if (voice.apr_rx_done) return true;
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	return false;
}

static void
voice_cvp_send_ch_info(uint16_t cvp_handle, uint32_t param_id, uint32_t ch, uint32_t bits)
{
	struct vss_cvp_set_ch_info_v2 cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.mem_size = (uint32_t)(sizeof(cmd) - 16);
	cmd.module_id = VSS_MODULE_CVD_GENERIC;
	cmd.param_id = param_id;
	cmd.param_size = 40;
	cmd.num_channels = ch;
	cmd.bits_per_sample = bits;
	cmd.channel_mapping[0] = 1;
	if (ch >= 2) cmd.channel_mapping[1] = 2;
	(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_SET_PARAM_V2, &cmd, (uint16_t)sizeof(cmd));
}

static void
voice_cvp_send_ep_media(uint16_t cvp_handle, uint32_t param_id, uint16_t port_id, uint16_t ch)
{
	struct vss_cvp_set_ep_media_v3 v3;
	memset(&v3, 0, sizeof(v3));
	v3.payload_size = (uint32_t)(sizeof(v3) - 16);
	v3.module_id = VSS_MODULE_CVD_GENERIC;
	v3.param_id = param_id;
	v3.param_size = 44;
	v3.port_id = port_id;
	v3.num_channels = ch;
	v3.bits_per_sample = 16;
	v3.sample_rate = 48000;
	v3.channel_mapping[0] = 1;
	if (ch >= 2) v3.channel_mapping[1] = 2;
	if (!voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_SET_PARAM_V3, &v3, (uint16_t)sizeof(v3)) ||
	    voice.apr_rx_status != 0) {
		struct vss_cvp_set_ep_media_v2 v2;
		memset(&v2, 0, sizeof(v2));
		v2.payload_size = (uint32_t)(sizeof(v2) - 16);
		v2.module_id = VSS_MODULE_CVD_GENERIC;
		v2.param_id = param_id;
		v2.param_size = 44;
		v2.port_id = port_id;
		v2.num_channels = ch;
		v2.bits_per_sample = 16;
		v2.sample_rate = 48000;
		v2.channel_mapping[0] = 1;
		if (ch >= 2) v2.channel_mapping[1] = 2;
		(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_SET_PARAM_V2, &v2, (uint16_t)sizeof(v2));
	}
}

static void
voice_cvp_send_mfc(uint16_t cvp_handle)
{
	struct vss_cvp_set_ch_mixer_v2 mix;
	struct vss_cvp_set_mfc_cfg_v2 mfc;

	memset(&mix, 0, sizeof(mix));
	mix.mem_size = (uint32_t)(sizeof(mix) - 16);
	mix.module_id = AUDPROC_MODULE_ID_MFC;
	mix.param_id = AUDPROC_CHMIXER_COEFF;
	mix.param_size = 20;
	mix.num_out_ch = 2;
	mix.num_in_ch = 1;
	mix.out_ch_map[0] = 1;
	mix.out_ch_map[1] = 2;
	mix.in_ch_map[0] = 1;
	mix.weight[0] = 0x4000u;
	mix.weight[1] = 0x4000u;
	(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_SET_PARAM_V2, &mix, (uint16_t)sizeof(mix));
	say("vayu-voice: CVP MFC ch_mixer status %#x\n", voice.apr_rx_status);

	memset(&mfc, 0, sizeof(mfc));
	mfc.mem_size = (uint32_t)(sizeof(mfc) - 16);
	mfc.module_id = AUDPROC_MODULE_ID_MFC;
	mfc.param_id = AUDPROC_MFC_OUT_MEDIA;
	mfc.param_size = 72;
	mfc.sample_rate = 48000;
	mfc.bits_per_sample = 16;
	mfc.num_channels = 2;
	mfc.channel_type[0] = 1;
	mfc.channel_type[1] = 2;
	(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_SET_PARAM_V2, &mfc, (uint16_t)sizeof(mfc));
	say("vayu-voice: CVP MFC media_fmt status %#x\n", voice.apr_rx_status);
}

static void
voice_cvp_setup_and_enable(uint16_t cvp_handle, uint16_t rx_port, uint16_t tx_port, bool has_tx)
{
	voice_cvp_send_ch_info(cvp_handle, VSS_PARAM_RX_CH_INFO, 2, 16);
	if (has_tx) {
		voice_cvp_send_ch_info(cvp_handle, VSS_PARAM_TX_CH_INFO, 2, 16);
	}
	voice_cvp_send_ch_info(cvp_handle, VSS_PARAM_EC_REF_CH_INFO, 2, 16);
	voice_cvp_send_ep_media(cvp_handle, VSS_PARAM_RX_EP_MEDIA, rx_port, 2);
	if (has_tx) {
		voice_cvp_send_ep_media(cvp_handle, VSS_PARAM_TX_EP_MEDIA, tx_port, 2);
	}
	(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_TOPOLOGY_COMMIT, NULL, 0);
	say("vayu-voice: CVP TOPOLOGY_COMMIT status %#x\n", voice.apr_rx_status);
	voice_cvp_send_mfc(cvp_handle);
	(void)voice_apr_send(VOICE_CVP_SVC(), cvp_handle, VSS_ICVP_ENABLE, NULL, 0);
	say("vayu-voice: CVP ENABLE status %#x\n", voice.apr_rx_status);
}

static void
voice_unmute_and_vol(uint16_t mvm_h, uint16_t cvs_h, uint16_t cvp_h)
{
	(void)mvm_h;
	struct vss_vol_set_step step = { .direction = 1, .value = 5, .ramp_duration_ms = 20 };
	if (!voice_apr_send(VOICE_CVP_SVC(), cvp_h, VSS_IVOL_SET_STEP, &step, sizeof(step)) ||
	    voice.apr_rx_status != 0) {
		step.value = 0;
		(void)voice_apr_send(VOICE_CVP_SVC(), cvp_h, VSS_IVOL_SET_STEP, &step, sizeof(step));
	}
	say("vayu-voice: CVP VOL_STEP(%u) status %#x\n", step.value, voice.apr_rx_status);
	for (uint16_t dir = 0; dir <= 1; dir++) {
		struct vss_vol_mute_v2 m = { .direction = dir, .mute_flag = 0, .ramp_duration_ms = 500 };
		(void)voice_apr_send(VOICE_CVP_SVC(), cvp_h, VSS_IVOL_MUTE_V2, &m, sizeof(m));
		if (cvs_h != 0) {
			(void)voice_apr_send(VOICE_CVS_SVC(), cvs_h, VSS_IVOL_MUTE_V2, &m, sizeof(m));
		}
	}
}

static void
voice_audio_start(void)
{
	static const struct {
		const char *vsid;
		bool use_v2;
		bool minimal;
		bool skip_vol;
		uint16_t dir;
		uint32_t tx_topo;
		uint32_t rx_topo;
	} profiles[6] = {
		{ "11C05000", true,  true,  true, 2, 0x00010F71u /*SM_ECNS*/, VSS_TOPO_RX_DEFAULT },
		{ "11C05000", true,  true,  true, 0, VSS_TOPO_NONE,           VSS_TOPO_RX_DEFAULT },
		{ "11C05000", true,  false, true, 2, 0x00010F71u /*SM_ECNS*/, VSS_TOPO_RX_DEFAULT },
		{ "11C05000", false, false, true, 0, VSS_TOPO_NONE,           VSS_TOPO_RX_DEFAULT },
		{ "11C05000", false, false, true, 0, VSS_TOPO_NONE,           VSS_TOPO_NONE       },
		{ "11C05000", true,  true,  true, 2, VSS_TOPO_NONE,           VSS_TOPO_NONE       },
	};
	uint32_t pidx = voice.audio_profile % 6u;
	char mvm_name[20];
	struct vss_cvp_create_v3 cvp;
	struct vss_cvp_create_v2 cvp2;
	uint16_t attach_h;
	uint8_t dual_en = 1;
	bool cvp_ok = false;
	bool cvp_has_tx = (profiles[pidx].dir == 2);
	bool is_minimal = profiles[pidx].minimal;

	if (voice.audio_active || voice.apr_ch == NULL || !voice.apr_ch->open) return;
	memset(mvm_name, 0, sizeof(mvm_name));
	strlcpy(mvm_name, profiles[pidx].vsid, sizeof(mvm_name));
	say("vayu-voice: audio start profile %u (vsid \"%s\" %s dir=%u rx_topo=%#x)\n",
	    pidx, mvm_name, profiles[pidx].use_v2 ? "V2" : "V3",
	    profiles[pidx].dir, profiles[pidx].rx_topo);
	vayu_audio_voice_set(true);
	if (!voice_apr_send(VOICE_MVM_SVC(), 0, VSS_IMVM_CREATE_CTL, mvm_name, (uint16_t)sizeof(mvm_name))) {
		say("vayu-voice: audio start: MVM create failed\n");
		vayu_audio_voice_set(false);
		return;
	}
	if (!voice.use_adsp_apr && (voice.apr_rx_status != 0 || voice.apr_rx_src_port == 0)) {
		voice.use_adsp_apr = true;
		if (!voice_apr_send(VOICE_MVM_SVC(), 0, VSS_IMVM_CREATE_CTL, mvm_name, (uint16_t)sizeof(mvm_name))) {
			voice.use_adsp_apr = false;
			say("vayu-voice: audio start: ADSP MVM create failed\n");
			vayu_audio_voice_set(false);
			return;
		}
		if (voice.apr_rx_status != 0 || voice.apr_rx_src_port == 0) {
			(void)voice_apr_send(VOICE_MVM_SVC(), 0, VSS_IMVM_CREATE_FULL, mvm_name, (uint16_t)sizeof(mvm_name));
		}
	}
	if (voice.apr_rx_status != 0 || voice.apr_rx_src_port == 0) {
		say("vayu-voice: audio start: MVM create status %#x port %#x\n",
		    voice.apr_rx_status, voice.apr_rx_src_port);
		vayu_audio_voice_set(false);
		return;
	}
	voice.mvm_handle = voice.apr_rx_src_port;

	if (!is_minimal &&
	    voice_apr_send(VOICE_CVS_SVC(), 0, VSS_ISTREAM_CREATE_CTL, mvm_name, (uint16_t)sizeof(mvm_name)) &&
	    voice.apr_rx_status == 0 && voice.apr_rx_src_port != 0) {
		voice.cvs_handle = voice.apr_rx_src_port;
		attach_h = voice.cvs_handle;
		(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_ATTACH_STREAM,
		    &attach_h, sizeof(attach_h));
		say("vayu-voice: CVS session %#x attached to MVM %#x (status %#x)\n",
		    voice.cvs_handle, voice.mvm_handle, voice.apr_rx_status);
	}
	(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_DUAL_CONTROL, &dual_en, sizeof(dual_en));
	say("vayu-voice: MVM DUAL_CONTROL status %#x\n", voice.apr_rx_status);

	if (profiles[pidx].use_v2) {
		memset(&cvp2, 0, sizeof(cvp2));
		cvp2.direction = profiles[pidx].dir;
		cvp2.tx_port_id = (profiles[pidx].dir == 2) ? VAYU_AFE_TX_PORT : 0xFFFFu;
		cvp2.tx_topology_id = profiles[pidx].tx_topo;
		cvp2.rx_port_id = VAYU_AFE_RX_PORT;
		cvp2.rx_topology_id = profiles[pidx].rx_topo;
		cvp2.profile_id = VSS_CAL_NET_NONE;
		memcpy(cvp2.session_name, mvm_name, sizeof(mvm_name));
		if (voice_apr_send(VOICE_CVP_SVC(), 0, VSS_ICVP_CREATE_V2, &cvp2, (uint16_t)sizeof(cvp2)) &&
		    voice.apr_rx_status == 0 && voice.apr_rx_src_port != 0) {
			voice.cvp_handle = voice.apr_rx_src_port;
			cvp_ok = true;
			say("vayu-voice: CVP V2 dir=%u port %#x (topo %#x)\n",
			    profiles[pidx].dir, voice.cvp_handle, profiles[pidx].rx_topo);
		}
	}
	if (!cvp_ok) {
		static const struct {
			uint32_t op;
			uint16_t dir;
			uint16_t tx_port;
			uint16_t rx_port;
			uint32_t tx_topo;
			uint32_t rx_topo;
			uint32_t prof;
			uint32_t mode;
		} cvp_tries[] = {
			{ VSS_ICVP_CREATE_V3, 0, 0xFFFFu,          VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_NONE,       VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
			{ VSS_ICVP_CREATE_V3, 0, 0xFFFFu,          VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
			{ VSS_ICVP_CREATE_V3, 2, VAYU_AFE_TX_PORT, VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_NONE,       VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
			{ VSS_ICVP_CREATE_V3, 2, VAYU_AFE_TX_PORT, VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
		};
		for (unsigned i = 0; i < sizeof(cvp_tries) / sizeof(cvp_tries[0]); i++) {
			memset(&cvp, 0, sizeof(cvp));
			cvp.direction = (i == 0) ? profiles[pidx].dir : cvp_tries[i].dir;
			cvp.tx_port_id = (cvp.direction == 2) ? VAYU_AFE_TX_PORT : 0xFFFFu;
			cvp.tx_topology_id = (i == 0) ? profiles[pidx].tx_topo : cvp_tries[i].tx_topo;
			cvp.rx_port_id = cvp_tries[i].rx_port;
			cvp.rx_topology_id = (i == 0) ? profiles[pidx].rx_topo : cvp_tries[i].rx_topo;
			cvp.profile_id = cvp_tries[i].prof;
			cvp.vocproc_mode = cvp_tries[i].mode;
			cvp.ec_ref_port_id = 0xFFFFu;
			memcpy(cvp.session_name, mvm_name, sizeof(mvm_name));
			bool ok = voice_apr_send(VOICE_CVP_SVC(), 0, cvp_tries[i].op, &cvp, (uint16_t)sizeof(cvp));
			if (ok && voice.apr_rx_status == 0 && voice.apr_rx_src_port != 0) {
				voice.cvp_handle = voice.apr_rx_src_port;
				cvp_ok = true;
				cvp_has_tx = (cvp.direction == 2);
				say("vayu-voice: CVP matched entry %u (op %#x dir %u port %#x)\n",
				    i, cvp_tries[i].op, cvp.direction, voice.cvp_handle);
				break;
			}
		}
	}
	if (cvp_ok) {
		if (is_minimal) {
			(void)voice_apr_send(VOICE_CVP_SVC(), voice.cvp_handle, VSS_ICVP_ENABLE, NULL, 0);
			say("vayu-voice: CVP ENABLE status %#x\n", voice.apr_rx_status);
		} else {
			voice_cvp_setup_and_enable(voice.cvp_handle, VAYU_AFE_RX_PORT, VAYU_AFE_TX_PORT, cvp_has_tx);
		}
		attach_h = voice.cvp_handle;
		if (voice.mvm_handle != 0) {
			(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_ATTACH_VP,
			    &attach_h, sizeof(attach_h));
			if (!is_minimal && !profiles[pidx].skip_vol) {
				voice_unmute_and_vol(voice.mvm_handle, voice.cvs_handle, voice.cvp_handle);
			}
			(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_START_V, NULL, 0);
		}
		voice.audio_active = true;
		say("vayu-voice: voice audio session started (mvm %#x cvs %#x cvp %#x afe rx %#x tx %#x)\n",
		    voice.mvm_handle, voice.cvs_handle, voice.cvp_handle, VAYU_AFE_RX_PORT, VAYU_AFE_TX_PORT);
	} else {
		if (voice.cvs_handle != 0) {
			if (voice.mvm_handle != 0) {
				attach_h = voice.cvs_handle;
				(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_DETACH_STREAM,
				    &attach_h, sizeof(attach_h));
			}
			(void)voice_apr_send(VOICE_CVS_SVC(), voice.cvs_handle, VSS_ICOMMON_DESTROY, NULL, 0);
			voice.cvs_handle = 0;
		}
		if (voice.mvm_handle != 0) {
			(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_ICOMMON_DESTROY, NULL, 0);
			voice.mvm_handle = 0;
		}
		vayu_audio_voice_set(false);
		say("vayu-voice: CVP failed; skipping MVM START_V so modem controls call cleanly\n");
	}
}

static void
voice_audio_stop(void)
{
	uint16_t detach_h;

	if (!voice.audio_active) return;
	if (voice.mvm_handle != 0) {
		(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_STOP_V, NULL, 0);
		if (voice.cvp_handle != 0) {
			detach_h = voice.cvp_handle;
			(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_DETACH_VP,
			    &detach_h, sizeof(detach_h));
		}
		if (voice.cvs_handle != 0) {
			detach_h = voice.cvs_handle;
			(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_IMVM_DETACH_STREAM,
			    &detach_h, sizeof(detach_h));
		}
		(void)voice_apr_send(VOICE_MVM_SVC(), voice.mvm_handle, VSS_ICOMMON_DESTROY, NULL, 0);
		voice.mvm_handle = 0;
	}
	if (voice.cvs_handle != 0) {
		(void)voice_apr_send(VOICE_CVS_SVC(), voice.cvs_handle, VSS_ICOMMON_DESTROY, NULL, 0);
		voice.cvs_handle = 0;
	}
	if (voice.cvp_handle != 0) {
		(void)voice_apr_send(VOICE_CVP_SVC(), voice.cvp_handle, VSS_ICVP_DISABLE, NULL, 0);
		(void)voice_apr_send(VOICE_CVP_SVC(), voice.cvp_handle, VSS_ICOMMON_DESTROY, NULL, 0);
		voice.cvp_handle = 0;
	}
	voice.audio_active = false;
	vayu_audio_voice_set(false);
	say("vayu-voice: voice audio session stopped\n");
}

/* QMI Voice request schemas */
struct voice_dial_qmi_req {
	char    calling_number[VAYU_VOICE_NUMBER_MAX];
	uint8_t call_type_valid;
	uint8_t call_type;
};
static const struct qmi_elem_info voice_dial_qmi_req_ei[] = {
	{
		.data_type = QMI_STRING,
		.elem_len = VAYU_VOICE_NUMBER_MAX,
		.elem_size = sizeof(char),
		.array_type = NO_ARRAY,
		.tlv_type = 0x01,
		.offset = offsetof(struct voice_dial_qmi_req, calling_number),
	},
	{
		.data_type = QMI_OPT_FLAG,
		.elem_len = 1,
		.elem_size = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct voice_dial_qmi_req, call_type_valid),
	},
	{
		.data_type = QMI_UNSIGNED_1_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct voice_dial_qmi_req, call_type),
	},
	{ .data_type = QMI_EOTI },
};

struct voice_call_id_qmi_req {
	uint8_t call_id;
};
static const struct qmi_elem_info voice_call_id_qmi_req_ei[] = {
	{
		.data_type = QMI_UNSIGNED_1_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x01,
		.offset = offsetof(struct voice_call_id_qmi_req, call_id),
	},
	{ .data_type = QMI_EOTI },
};

/* Safe QMI helper using qmi_send_request() and raw response capture. */
static int
voice_qmi_request(uint16_t msg_id, const struct qmi_elem_info *req_ei, const void *req_data,
    uint8_t *resp_buf, size_t resp_cap, size_t *resp_len_out,
    uint16_t *qmi_result_out, uint16_t *qmi_error_out)
{
	struct qmi_txn txn;
	struct sockaddr_qrtr to;
	struct vayu_cell_result dummy_res = { 0 };
	static const struct qmi_elem_info empty_ei[] = { { .data_type = QMI_EOTI } };
	static const struct qmi_elem_info result_only_ei[] = {
		{
			.data_type = QMI_STRUCT,
			.elem_len = 1,
			.elem_size = sizeof(struct vayu_cell_result),
			.array_type = NO_ARRAY,
			.tlv_type = 0x02,
			.offset = 0,
			.ei_array = vayu_cell_result_ei,
		},
		{ .data_type = QMI_EOTI },
	};
	int ret;

	lck_mtx_lock(&voice_lock);
	if (!voice.service_up || !voice.qmi_up || voice.stop) {
		lck_mtx_unlock(&voice_lock);
		return -ENODEV;
	}
	to = (struct sockaddr_qrtr){
		.sq_family = AF_QIPCRTR,
		.sq_node = voice.node,
		.sq_port = voice.port,
	};
	lck_mtx_unlock(&voice_lock);

	ret = qmi_txn_init(&voice.qmi, &txn, result_only_ei, &dummy_res);
	if (ret < 0) return ret;
	if (resp_buf != NULL && resp_cap > 0) {
		txn.raw = resp_buf;
		txn.raw_size = resp_cap;
	}

	ret = qmi_send_request(&voice.qmi, &to, &txn, msg_id, 128,
	    req_ei != NULL ? req_ei : empty_ei,
	    req_data != NULL ? req_data : &dummy_res);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, VAYU_VOICE_TIMEOUT_MS);
	if (ret < 0) return ret;
	if (resp_len_out != NULL) *resp_len_out = txn.raw_length;
	if (qmi_result_out != NULL) *qmi_result_out = dummy_res.result;
	if (qmi_error_out != NULL) *qmi_error_out = dummy_res.error;
	return 0;
}

static bool
voice_find_tlv(const uint8_t *msg, size_t len, uint8_t wanted_type, const uint8_t **val, uint16_t *val_len)
{
	size_t off = 7;
	while (off + 3 <= len) {
		uint8_t t = msg[off];
		uint16_t l = (uint16_t)(msg[off + 1] | (msg[off + 2] << 8));
		off += 3;
		if (off + l > len) break;
		if (t == wanted_type) {
			*val = msg + off;
			*val_len = l;
			return true;
		}
		off += l;
	}
	return false;
}

static void
voice_parse_call_info(const uint8_t *msg, size_t len)
{
	const uint8_t *v;
	uint16_t vl;

	lck_mtx_lock(&voice_lock);
	voice.status.call_count = 0;
	voice.status.call_id = 0;
	voice.status.call_state = VAYU_VOICE_STATE_NONE;
	voice.status.call_type = 0;
	voice.status.direction = 0;
	/* TLV 0x10 (GET_ALL_CALL_INFO) or TLV 0x01 (ALL_CALL_STATUS_IND):
	 * count (1 byte), then entries of (call_id, call_state, call_type, direction, mode, ...) */
	if (voice_find_tlv(msg, len, 0x10, &v, &vl) || voice_find_tlv(msg, len, 0x01, &v, &vl)) {
		if (vl >= 1) {
			uint8_t n = v[0];
			voice.status.call_count = n;
			if (n == 0) {
				voice.status.number[0] = '\0';
			} else if (vl >= 5) {
				voice.status.call_id = v[1];
				voice.status.call_state = v[2];
				voice.status.call_type = v[3];
				voice.status.direction = v[4];
			}
		}
	}
	if (voice.status.call_count > 0 && voice_find_tlv(msg, len, 0x11, &v, &vl)) {
		if (vl >= 4 && v[0] >= 1) {
			uint8_t nlen = v[3];
			if (nlen > 0 && (size_t)4 + nlen <= vl) {
				size_t copy_len = nlen < sizeof(voice.status.number) - 1
				    ? nlen : sizeof(voice.status.number) - 1;
				memcpy(voice.status.number, v + 4, copy_len);
				voice.status.number[copy_len] = '\0';
			}
		}
	}
	lck_mtx_unlock(&voice_lock);
}

static int
voice_refresh(void)
{
	uint8_t raw[512];
	size_t raw_len = 0;
	uint16_t res = 0, err = 0;
	int ret;

	ret = voice_qmi_request(QMI_VOICE_GET_ALL_CALL_INFO, NULL, NULL, raw, sizeof(raw), &raw_len, &res, &err);
	lck_mtx_lock(&voice_lock);
	voice.status.last_qmi_result = res;
	voice.status.last_qmi_error = err;
	lck_mtx_unlock(&voice_lock);
	if (ret == 0 && res == 0) {
		uint32_t prev_cnt = voice.status.call_count;
		uint8_t prev_st = voice.status.call_state;
		voice_parse_call_info(raw, raw_len);
		if (voice.status.call_count != prev_cnt || voice.status.call_state != prev_st) {
			const uint8_t *ci_v = NULL;
			uint16_t ci_l = 0;
			uint8_t call_mode = 0xff;
			if ((voice_find_tlv(raw, raw_len, 0x10, &ci_v, &ci_l) ||
			     voice_find_tlv(raw, raw_len, 0x01, &ci_v, &ci_l)) &&
			    ci_l >= 6 && ci_v[0] > 0) {
				call_mode = ci_v[5];
			}
			say("vayu-voice: CALL_INFO count %u state %u id %u type %u dir %u mode %u num=%s (len %zu)\n",
			    voice.status.call_count, voice.status.call_state,
			    voice.status.call_id, voice.status.call_type, voice.status.direction, call_mode,
			    voice.status.number, raw_len);
			if (voice.status.call_state == VAYU_VOICE_STATE_DISCONNECTING ||
			    voice.status.call_state == VAYU_VOICE_STATE_END) {
				size_t off = 7;
				while (off + 3 <= raw_len) {
					uint8_t t = raw[off];
					uint16_t l = (uint16_t)(raw[off + 1] | (raw[off + 2] << 8));
					off += 3;
					if (off + l > raw_len) break;
					if (t != 0x02 && t != 0x10 && l > 0) {
						char hx[64];
						size_t k = 0;
						for (uint16_t j = 0; j < l && j < 16 && k + 3 < sizeof(hx); j++) {
							k += (size_t)snprintf(hx + k, sizeof(hx) - k, "%02x ", raw[off + j]);
						}
						say("vayu-voice: CALL_END TLV %#x len %u: %s\n", t, l, hx);
					}
					off += l;
				}
			}
			if (voice.status.call_count == 0 && voice.audio_active) {
				voice_audio_stop();
			} else if (voice.status.call_count > 0 && !voice.audio_active &&
			           (voice.status.call_state == VAYU_VOICE_STATE_CONVERSATION ||
			            voice.status.call_state == VAYU_VOICE_STATE_ALERTING)) {
				voice_audio_start();
			}
			if (voice.status.call_count > 0 && voice.status.call_state == VAYU_VOICE_STATE_CONVERSATION) {
				static bool probed_full = false;
				if (!probed_full) {
					static const char *const vsids[] = { "11C05000", "11DC5000", "default modem voice", "default volte voice" };
					probed_full = true;
					for (unsigned k = 0; k < 4; k++) {
						char vn[20];
						memset(vn, 0, sizeof(vn));
						strlcpy(vn, vsids[k], sizeof(vn));
						if (voice_apr_send(VOICE_MVM_SVC(), 0, VSS_IMVM_CREATE_FULL, vn, (uint16_t)sizeof(vn))) {
							uint16_t fh = voice.apr_rx_src_port;
							say("vayu-voice: FULL_PROBE \"%s\" -> status %#x port %#x\n",
							    vn, voice.apr_rx_status, fh);
							if (voice.apr_rx_status == 0 && fh != 0) {
								(void)voice_apr_send(VOICE_MVM_SVC(), fh, VSS_ICOMMON_DESTROY, NULL, 0);
							}
						}
					}
				}
			}
		}
	}
	return ret;
}

static int
voice_dial(struct vayu_voice_dial *req)
{
	struct voice_dial_qmi_req qreq;
	size_t nlen = strnlen(req->number, VAYU_VOICE_NUMBER_MAX - 1);
	uint8_t raw[128];
	size_t raw_len = 0;
	uint16_t res = 0, err = 0;
	const uint8_t *v;
	uint16_t vl;
	int ret;

	char clean[VAYU_VOICE_NUMBER_MAX];
	size_t clen = 0;
	for (size_t i = 0; i < nlen && clen + 1 < sizeof(clean); i++) {
		char c = req->number[i];
		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#') {
			clean[clen++] = c;
		}
	}
	clean[clen] = '\0';
	if (clen == 0) return EINVAL;
	memset(&qreq, 0, sizeof(qreq));
	if (clen == 11 && (clean[0] == '7' || clean[0] == '8') && clean[1] >= '0' && clean[1] <= '9' &&
	    clen + 1 < VAYU_VOICE_NUMBER_MAX) {
		qreq.calling_number[0] = '+';
		qreq.calling_number[1] = '7';
		memcpy(qreq.calling_number + 2, clean + 1, clen - 1);
		nlen = clen + 1;
		qreq.calling_number[nlen] = '\0';
	} else if (clen == 10 && clean[0] == '9' && clen + 2 < VAYU_VOICE_NUMBER_MAX) {
		qreq.calling_number[0] = '+';
		qreq.calling_number[1] = '7';
		memcpy(qreq.calling_number + 2, clean, clen);
		nlen = clen + 2;
		qreq.calling_number[nlen] = '\0';
	} else {
		memcpy(qreq.calling_number, clean, clen);
		nlen = clen;
		qreq.calling_number[nlen] = '\0';
	}
	qreq.call_type_valid = 1;
	qreq.call_type = req->call_type;

	say("vayu-voice: DIAL_CALL len %zu prefix \"%c%c%c\" type %u\n", nlen,
	    qreq.calling_number[0],
	    nlen > 1 ? qreq.calling_number[1] : ' ',
	    nlen > 2 ? qreq.calling_number[2] : ' ',
	    req->call_type);
	ret = voice_qmi_request(QMI_VOICE_DIAL_CALL, voice_dial_qmi_req_ei, &qreq, raw, sizeof(raw), &raw_len, &res, &err);
	req->qmi_error = err;
	req->call_id = 0;
	lck_mtx_lock(&voice_lock);
	voice.status.last_qmi_result = res;
	voice.status.last_qmi_error = err;
	if (ret == 0 && res == 0) {
		if (voice_find_tlv(raw, raw_len, 0x10, &v, &vl) && vl >= 1) {
			req->call_id = v[0];
			voice.status.call_id = v[0];
		}
		voice.status.call_count = 1;
		voice.status.call_state = VAYU_VOICE_STATE_ORIGINATING;
		voice.status.call_type = req->call_type;
		strlcpy(voice.status.number, req->number, sizeof(voice.status.number));
	}
	lck_mtx_unlock(&voice_lock);
	say("vayu-voice: DIAL_CALL result %u error %u call_id %u (ret %d)\n", res, err, req->call_id, ret);
	if (ret == 0 && res == 0) voice_audio_start();
	return ret < 0 ? -ret : (res != 0 ? EIO : 0);
}

static int
voice_call_op(uint16_t msg_id, const char *name, struct vayu_voice_call_op *op)
{
	struct voice_call_id_qmi_req qreq = { .call_id = op->call_id };
	uint8_t raw[64];
	size_t raw_len = 0;
	uint16_t res = 0, err = 0;
	int ret;

	ret = voice_qmi_request(msg_id, voice_call_id_qmi_req_ei, &qreq, raw, sizeof(raw), &raw_len, &res, &err);
	op->qmi_error = err;
	say("vayu-voice: %s call_id %u -> result %u error %u (ret %d)\n", name, op->call_id, res, err, ret);
	if (msg_id == QMI_VOICE_ANSWER_CALL && ret == 0 && res == 0) voice_audio_start();
	if (msg_id == QMI_VOICE_END_CALL) voice_audio_stop();
	return ret < 0 ? -ret : (res != 0 ? EIO : 0);
}

static int
voice_new_server(struct qmi_handle *qmi, struct qmi_service *service)
{
	int ret = hakios_qmi_connect(qmi->sock, service->node, service->port);
	if (ret != 0) return ret;
	lck_mtx_lock(&voice_lock);
	voice.node = service->node;
	voice.port = service->port;
	voice.version = service->version;
	voice.service_up = true;
	voice.status.service_up = 1;
	lck_mtx_unlock(&voice_lock);
	say("vayu-voice: QMI Voice (0x09) UP at node %u port %u version %u\n",
	    service->node, service->port, service->version);
	return 0;
}

static void
voice_del_server(struct qmi_handle *qmi __unused, struct qmi_service *service)
{
	lck_mtx_lock(&voice_lock);
	if (voice.node == service->node && voice.port == service->port) {
		voice.service_up = false;
		voice.status.service_up = 0;
	}
	lck_mtx_unlock(&voice_lock);
}

static const struct qmi_ops voice_qmi_ops = {
	.new_server = voice_new_server,
	.del_server = voice_del_server,
};

static int voice_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused) { return 0; }
static int voice_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused) { return 0; }

static int
voice_read(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	struct vayu_voice_status snap;
	size_t avail;

	lck_mtx_lock(&voice_lock);
	snap = voice.status;
	lck_mtx_unlock(&voice_lock);
	off_t off = uio_offset(uio);
	if (off < 0 || (size_t)off >= sizeof(snap)) return 0;
	avail = sizeof(snap) - (size_t)off;
	return uiomove((caddr_t)&snap + off, (int)avail, uio);
}

static int
voice_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int fflag __unused, struct proc *p __unused)
{
	switch (cmd) {
	case VAYU_VOICE_IOC_STATUS:
		if (voice.service_up) (void)voice_refresh();
		lck_mtx_lock(&voice_lock);
		*(struct vayu_voice_status *)data = voice.status;
		lck_mtx_unlock(&voice_lock);
		return 0;
	case VAYU_VOICE_IOC_DIAL:
		return voice_dial((struct vayu_voice_dial *)data);
	case VAYU_VOICE_IOC_END:
		return voice_call_op(QMI_VOICE_END_CALL, "END_CALL", (struct vayu_voice_call_op *)data);
	case VAYU_VOICE_IOC_ANSWER:
		return voice_call_op(QMI_VOICE_ANSWER_CALL, "ANSWER_CALL", (struct vayu_voice_call_op *)data);
	case VAYU_VOICE_IOC_REFRESH:
		return voice_refresh() < 0 ? EIO : 0;
	case VAYU_VOICE_IOC_SET_PROFILE: {
		uint32_t p = *(uint32_t *)data;
		voice.audio_profile = p % 6u;
		if (voice.audio_active) {
			voice_audio_stop();
			voice_audio_start();
		}
		return 0;
	}
	case _IOW('V', 7, uint32_t): {
		uint32_t pct = *(uint32_t *)data;
		if (pct > 100) pct = 100;
		vayu_audio_voice_set_volume(pct);
		if (voice.audio_active && voice.cvp_handle != 0) {
			struct vss_vol_set_step step = {
				.direction = 1,
				.value = (uint16_t)(pct * 7u / 100u),
				.ramp_duration_ms = 20,
			};
			(void)voice_apr_send(VOICE_CVP_SVC(), voice.cvp_handle, VSS_IVOL_SET_STEP, &step, sizeof(step));
		}
		return 0;
	}
	default:
		return ENOTTY;
	}
}

static struct cdevsw voice_cdevsw = {
	.d_open = voice_open,
	.d_close = voice_close,
	.d_read = voice_read,
	.d_write = eno_rdwrt,
	.d_ioctl = voice_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

static void
voice_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t waited = 0;
	int ret;

	ret = qmi_handle_init(&voice.qmi, 2048, &voice_qmi_ops, NULL);
	if (ret < 0) {
		say("vayu-voice: qmi_handle_init failed (%d)\n", ret);
		goto out;
	}
	voice.qmi_up = true;
	ret = qmi_add_lookup(&voice.qmi, QMI_VOICE_SERVICE, 2, 0);
	if (ret < 0) {
		say("vayu-voice: qmi_add_lookup failed (%d)\n", ret);
		goto out;
	}
	while (!voice.service_up && !voice.stop && waited < 30000) {
		delay_for_interval(100, NSEC_PER_MSEC);
		waited += 100;
	}
	if (!voice.service_up) {
		say("vayu-voice: QMI Voice (0x09) not announced in %u ms\n", waited);
		goto out;
	}
	ret = voice_refresh();
	say("vayu-voice: GET_ALL_CALL_INFO ret %d result %u error %u calls %u (/dev/vayu-voice ready)\n",
	    ret, voice.status.last_qmi_result, voice.status.last_qmi_error, voice.status.call_count);
	/* Probe modem APR MVM (apr_voice_svc) once open: create & immediately destroy control session. */
	for (unsigned w = 0; w < 50 && voice.apr_ch != NULL && !voice.apr_ch->open && !voice.stop; w++) {
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	if (voice.apr_ch != NULL && voice.apr_ch->open && !voice.stop) {
		static const char mvm_name[20] = "11C05000"; /* VOICEMMODE1_VSID_STR */
		say("vayu-voice: apr_voice_svc OPEN; probing MVM session\n");
		if (voice_apr_send(APR_SVC_MVM, 0, VSS_IMVM_CREATE_CTL, mvm_name, (uint16_t)sizeof(mvm_name))) {
			uint16_t handle = voice.apr_rx_src_port;
			say("vayu-voice: MVM control session OK (handle %#x, status %#x)\n", handle, voice.apr_rx_status);
			if (handle != 0) {
				(void)voice_apr_send(APR_SVC_MVM, handle, VSS_ICOMMON_DESTROY, NULL, 0);
			} else if (voice.apr_rx_status != 0) {
				uint32_t rx_op = 0, w0 = 0, w1 = 0;
				uint16_t rx_port = 0;
				if (vayu_audio_apr_cmd(APR_SVC_ADSP_MVM, 0, VSS_IMVM_CREATE_CTL, mvm_name,
				    (uint16_t)sizeof(mvm_name), &rx_op, &w0, &w1, &rx_port)) {
					say("vayu-voice: ADSP MVM probe: rx_op %#x w0 %#x status %#x port %#x\n",
					    rx_op, w0, w1, rx_port);
					if (w1 == 0 && (rx_port != 0 || rx_op == 0x100beu)) {
						voice.use_adsp_apr = true;
						if (rx_port != 0) {
							uint8_t dual_en = 1;
							(void)voice_apr_send(APR_SVC_ADSP_MVM, rx_port, VSS_IMVM_DUAL_CONTROL, &dual_en, sizeof(dual_en));
							say("vayu-voice: ADSP MVM DUAL_CONTROL probe status %#x\n", voice.apr_rx_status);
							(void)voice_apr_send(APR_SVC_ADSP_MVM, rx_port, VSS_ICOMMON_DESTROY, NULL, 0);
						}
						(void)vayu_audio_ensure_rx_port();
						/* Probe CVS and CVP creation + setup on ADSP */
						static const char mvm_s[20] = "11C05000"; /* VOICEMMODE1_VSID_STR */
						uint16_t probe_cvs = 0;
						if (voice_apr_send(APR_SVC_ADSP_CVS, 0, VSS_ISTREAM_CREATE_CTL, mvm_s, (uint16_t)sizeof(mvm_s))) {
							say("vayu-voice: ADSP CVS probe(0x11140): op %#x status %#x port %#x\n",
							    voice.apr_rx_opcode, voice.apr_rx_status, voice.apr_rx_src_port);
							if (voice.apr_rx_status == 0 && voice.apr_rx_src_port != 0) {
								probe_cvs = voice.apr_rx_src_port;
							}
						}
						static const struct {
							uint32_t op;
							uint16_t dir, tx_p, rx_p;
							uint32_t tx_t, rx_t, prof, mode;
						} p_tries[] = {
							{ VSS_ICVP_CREATE_V3, 2, VAYU_AFE_TX_PORT, VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
							{ VSS_ICVP_CREATE_V3, 2, VAYU_AFE_TX_PORT, VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_NONE,       VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
							{ VSS_ICVP_CREATE_V2, 2, VAYU_AFE_TX_PORT, VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
							{ VSS_ICVP_CREATE_V3, 1, 0xFFFFu,          VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
							{ VSS_ICVP_CREATE_V3, 1, 0xFFFFu,          VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_NONE,       VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
							{ VSS_ICVP_CREATE_V2, 1, 0xFFFFu,          VAYU_AFE_RX_PORT, VSS_TOPO_NONE, VSS_TOPO_RX_DEFAULT, VSS_CAL_NET_NONE, VSS_MODE_EC_INT_MIXING },
						};
						for (unsigned pi = 0; pi < sizeof(p_tries) / sizeof(p_tries[0]); pi++) {
							struct vss_cvp_create_v3 v3;
							memset(&v3, 0, sizeof(v3));
							v3.direction = p_tries[pi].dir;
							v3.tx_port_id = p_tries[pi].tx_p;
							v3.tx_topology_id = p_tries[pi].tx_t;
							v3.rx_port_id = p_tries[pi].rx_p;
							v3.rx_topology_id = p_tries[pi].rx_t;
							v3.profile_id = p_tries[pi].prof;
							v3.vocproc_mode = p_tries[pi].mode;
							v3.ec_ref_port_id = 0xFFFFu;
							memcpy(v3.session_name, mvm_s, sizeof(mvm_s));
							if (voice_apr_send(APR_SVC_ADSP_CVP, 0, p_tries[pi].op, &v3, (uint16_t)sizeof(v3))) {
								say("vayu-voice: ADSP CVP probe idx %u (op %#x dir %u): status %#x port %#x\n",
								    pi, p_tries[pi].op, p_tries[pi].dir, voice.apr_rx_status, voice.apr_rx_src_port);
								if (voice.apr_rx_status == 0 && voice.apr_rx_src_port != 0) {
									uint16_t cp = voice.apr_rx_src_port;
									voice_cvp_setup_and_enable(cp, p_tries[pi].rx_p, p_tries[pi].tx_p, p_tries[pi].dir == 2);
									voice_unmute_and_vol(0, probe_cvs, cp);
									(void)voice_apr_send(APR_SVC_ADSP_CVP, cp, VSS_ICVP_DISABLE, NULL, 0);
									(void)voice_apr_send(APR_SVC_ADSP_CVP, cp, VSS_ICOMMON_DESTROY, NULL, 0);
									break;
								}
							}
						}
						if (probe_cvs != 0) {
							(void)voice_apr_send(APR_SVC_ADSP_CVS, probe_cvs, VSS_ICOMMON_DESTROY, NULL, 0);
						}
					}
				} else {
					say("vayu-voice: ADSP MVM probe: NO ANSWER\n");
				}
			}
		} else {
			say("vayu-voice: MVM control session probe timed out\n");
		}
	}
	while (!voice.stop) {
		if (voice.service_up && (voice.status.call_count > 0 || voice.audio_active)) {
			(void)voice_refresh();
			delay_for_interval(250, NSEC_PER_MSEC);
		} else {
			delay_for_interval(1000, NSEC_PER_MSEC);
		}
	}
out:
	if (voice.qmi_up) {
		qmi_handle_release(&voice.qmi);
		voice.qmi_up = false;
	}
	lck_mtx_lock(&voice_lock);
	voice.running = false;
	voice.service_up = false;
	voice.status.service_up = 0;
	lck_mtx_unlock(&voice_lock);
	thread_terminate(current_thread());
}

int
vayu_voice_start(struct vayu_qrtr *q, struct vayu_glink *g, struct vayu_glink_channel *apr_ch)
{
	uint32_t level = 0, lte = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_voice", &level, sizeof(level))) {
		if (PE_parse_boot_argn("vayu_lte", &lte, sizeof(lte)) && lte == 1) {
			level = 1;
		}
	}
	if (level == 0) return 0;
	if (voice.started) return 0;
	if (q == NULL || q->glink == NULL || !q->glink->up) return 0;

	lck_mtx_lock(&voice_lock);
	memset(&voice.status, 0, sizeof(voice.status));
	voice.status.version = VAYU_VOICE_VERSION;
	voice.glink = g;
	voice.apr_ch = apr_ch;
	voice.stop = false;
	voice.started = true;
	voice.running = true;
	if (!voice.dev_made) {
		int major = cdevsw_add(-1, &voice_cdevsw);
		if (major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
		    0666, "vayu-voice") != NULL) {
			voice.dev_made = true;
			say("vayu-voice: /dev/vayu-voice (0666) created\n");
		}
	}
	lck_mtx_unlock(&voice_lock);

	if (kernel_thread_start(voice_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		return 0;
	}
	lck_mtx_lock(&voice_lock);
	voice.running = false;
	voice.started = false;
	lck_mtx_unlock(&voice_lock);
	return -ENOMEM;
}

void
vayu_voice_stop(void)
{
	voice.stop = true;
}
