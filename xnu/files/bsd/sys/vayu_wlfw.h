/*
 * vayu_wlfw.h -- the WLFW QMI service as a WCN3990 (vayu) speaks it.
 *
 * Verified against Linux 6.6.30's ath10k (drivers/net/wireless/ath/ath10k/qmi_wlfw_v01.h,
 * ISC): the WLAN firmware loader of the *modem* image serves this on QMI service 0x45,
 * version 1. It is the same protocol family as redwood_wlfw.c's (a WCN6750's loader) but NOT
 * the same message numbers: redwood's tables must not be reused as they are.
 *
 * The file is numbers and layouts only; the code that speaks it (a port of ath10k's qmi.c)
 * comes next, on the QRTR/GLINK path that redwood_qrtr.c already gives.
 */

#ifndef _VAYU_WLFW_H_
#define _VAYU_WLFW_H_

#include <sys/types.h>

#define VAYU_WLFW_SERVICE_ID            0x45
#define VAYU_WLFW_SERVICE_VERSION       0x01

/* messages: requests/indications and their responses share a number */
#define VAYU_WLFW_IND_REGISTER          0x0020
#define VAYU_WLFW_FW_READY_IND          0x0021
#define VAYU_WLFW_WLAN_MODE             0x0022
#define VAYU_WLFW_WLAN_CFG              0x0023
#define VAYU_WLFW_CAP                   0x0024
#define VAYU_WLFW_BDF_DOWNLOAD          0x0025
#define VAYU_WLFW_CAL_REPORT            0x0026
#define VAYU_WLFW_CAL_DOWNLOAD          0x0027
#define VAYU_WLFW_INITIATE_CAL_DOWNLOAD 0x0028
#define VAYU_WLFW_CAL_UPDATE            0x0029
#define VAYU_WLFW_INITIATE_CAL_UPDATE   0x002a
#define VAYU_WLFW_MSA_READY_IND         0x002b
#define VAYU_WLFW_PIN_CONNECT_RESULT    0x002c
#define VAYU_WLFW_MSA_INFO              0x002d
#define VAYU_WLFW_MSA_READY             0x002e
#define VAYU_WLFW_INI                   0x002f
#define VAYU_WLFW_ATHDIAG_READ          0x0030
#define VAYU_WLFW_ATHDIAG_WRITE         0x0031
#define VAYU_WLFW_VBATT                 0x0032
#define VAYU_WLFW_MAC_ADDR              0x0033
#define VAYU_WLFW_HOST_CAP              0x0034
#define VAYU_WLFW_REQUEST_MEM_IND       0x0035
#define VAYU_WLFW_RESPOND_MEM           0x0036
#define VAYU_WLFW_MEM_READY_IND         0x0037
#define VAYU_WLFW_FW_INIT_DONE_IND      0x0038
#define VAYU_WLFW_REJUVENATE_IND        0x0039
#define VAYU_WLFW_REJUVENATE_ACK        0x003a
#define VAYU_WLFW_DYNAMIC_FEATURE_MASK  0x003b
#define VAYU_WLFW_M3_INFO               0x003c
#define VAYU_WLFW_XO_CAL_IND            0x003d

/* what the firmware says it is ready for (ind-register response / fw-status) */
#define VAYU_WLFW_ALREADY_REGISTERED    0x00000001ull
#define VAYU_WLFW_FW_READY              0x00000002ull
#define VAYU_WLFW_MSA_READY             0x00000004ull
#define VAYU_WLFW_MEM_READY             0x00000008ull
#define VAYU_WLFW_FW_INIT_DONE          0x00000010ull

/* the modes WLAN_MODE asks for */
#define VAYU_WLFW_MISSION               0
#define VAYU_WLFW_FTM                   1
#define VAYU_WLFW_EPPING                2
#define VAYU_WLFW_WALTEST               3
#define VAYU_WLFW_OFF                   4
#define VAYU_WLFW_CCPM                  5
#define VAYU_WLFW_QVIT                  6
#define VAYU_WLFW_CALIBRATION           7

#define VAYU_WLFW_PIPEDIR_NONE          0
#define VAYU_WLFW_PIPEDIR_IN            1
#define VAYU_WLFW_PIPEDIR_OUT           2
#define VAYU_WLFW_PIPEDIR_INOUT         3

#define VAYU_WLFW_MEM_TYPE_MSA          0
#define VAYU_WLFW_MEM_TYPE_DDR          1

#define VAYU_WLFW_CE_ATTR_FLAGS         0x00
#define VAYU_WLFW_CE_ATTR_NO_SNOOP      0x01
#define VAYU_WLFW_CE_ATTR_BYTE_SWAP     0x02
#define VAYU_WLFW_CE_ATTR_SWIZZLE_DESC  0x04
#define VAYU_WLFW_CE_ATTR_DISABLE_INTR  0x08
#define VAYU_WLFW_CE_ATTR_ENABLE_POLL   0x10

/* the limits the protocol encodes (QMI_WLFW_MAX_*_V01) */
#define VAYU_WLFW_MAX_MEM_REG           2
#define VAYU_WLFW_MAX_NUM_MEM_SEG       16
#define VAYU_WLFW_MAX_NUM_CAL           5
#define VAYU_WLFW_MAX_DATA_SIZE         6144
#define VAYU_WLFW_FUNCTION_NAME_LEN     128
#define VAYU_WLFW_MAX_NUM_CE            12
#define VAYU_WLFW_MAX_TIMESTAMP_LEN     32
#define VAYU_WLFW_MAX_NUM_GPIO          32
#define VAYU_WLFW_MAX_BUILD_ID_LEN      128
#define VAYU_WLFW_MAX_NUM_MEM_CFG       2
#define VAYU_WLFW_MAX_STR_LEN           16
#define VAYU_WLFW_MAX_NUM_SHADOW_REG    24
#define VAYU_WLFW_MAX_SHADOW_REG_V2     36
#define VAYU_WLFW_MAX_NUM_SVC           24
#define VAYU_WLFW_MAC_ADDR_SIZE         6

/* the structures the messages carry (little-endian on the wire) */
struct vayu_wlfw_ce_tgt_pipe_cfg {
	uint32_t pipe_num;
	uint32_t pipe_dir;
	uint32_t nentries;
	uint32_t nbytes_max;
	uint32_t flags;
} __attribute__((packed));

struct vayu_wlfw_ce_svc_pipe_cfg {
	uint32_t service_id;
	uint32_t pipe_dir;
	uint32_t pipe_num;
} __attribute__((packed));

struct vayu_wlfw_shadow_reg_cfg {
	uint16_t id;
	uint16_t offset;
} __attribute__((packed));

struct vayu_wlfw_shadow_reg_v2_cfg {
	uint32_t addr;
} __attribute__((packed));

struct vayu_wlfw_memory_region_info {
	uint64_t region_addr;
	uint32_t size;
	uint8_t secure_flag;
} __attribute__((packed));

struct vayu_wlfw_mem_cfg {
	uint64_t offset;
	uint32_t size;
	uint8_t secure_flag;
} __attribute__((packed));

#endif /* _VAYU_WLFW_H_ */
