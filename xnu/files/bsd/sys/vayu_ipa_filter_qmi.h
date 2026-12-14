/* Shared production/host-test schemas for IPA 0x23 response and 0x24 exchange. */
#ifndef _SYS_VAYU_IPA_FILTER_QMI_H_
#define _SYS_VAYU_IPA_FILTER_QMI_H_
#include <stddef.h>
#include <stdint.h>
#include <sys/hakios.qmi.h>
#include <sys/vayu_ipa_filter.h>
#define F_EI(dt, st, field, tlv) { .data_type=(dt), .elem_len=1, .elem_size=sizeof(((st *)0)->field), .array_type=NO_ARRAY, .tlv_type=(tlv), .offset=offsetof(st, field) }
#define F_OPT(st, field, tlv) F_EI(QMI_OPT_FLAG, st, field, tlv)
#define F_STRUCT(st, field, tlv, table) { .data_type=QMI_STRUCT, .elem_len=1, .elem_size=sizeof(((st *)0)->field), .array_type=NO_ARRAY, .tlv_type=(tlv), .offset=offsetof(st, field), .ei_array=(table) }
struct vayu_ipa_filter_result { uint16_t result, error; };
static const struct qmi_elem_info vayu_ipa_filter_result_ei[] = {
	F_EI(QMI_UNSIGNED_2_BYTE, struct vayu_ipa_filter_result, result, QMI_COMMON_TLV_TYPE),
	F_EI(QMI_UNSIGNED_2_BYTE, struct vayu_ipa_filter_result, error, QMI_COMMON_TLV_TYPE),
	{ .data_type=QMI_EOTI },
};
struct vayu_ipa_filter_response {
	struct vayu_ipa_filter_result result;
	uint8_t rule_id_valid; uint32_t rule_id_count; uint32_t rule_id[VAYU_IPA_MAX_FILTERS];
};
static const struct qmi_elem_info vayu_ipa_filter_response_ei[] = {
	F_STRUCT(struct vayu_ipa_filter_response, result, 0x02, vayu_ipa_filter_result_ei),
	F_OPT(struct vayu_ipa_filter_response, rule_id_valid, 0x11),
	{ .data_type=QMI_DATA_LEN, .elem_len=1, .elem_size=sizeof(uint8_t), .array_type=NO_ARRAY, .tlv_type=0x11, .offset=offsetof(struct vayu_ipa_filter_response, rule_id_count) },
	{ .data_type=QMI_UNSIGNED_4_BYTE, .elem_len=VAYU_IPA_MAX_FILTERS, .elem_size=sizeof(uint32_t), .array_type=VAR_LEN_ARRAY, .tlv_type=0x11, .offset=offsetof(struct vayu_ipa_filter_response, rule_id) },
	{ .data_type=QMI_EOTI },
};
struct vayu_ipa_filter_index { uint32_t handle, index; };
static const struct qmi_elem_info vayu_ipa_filter_index_ei[] = {
	F_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_index, handle, QMI_COMMON_TLV_TYPE),
	F_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_index, index, QMI_COMMON_TLV_TYPE),
	{ .data_type=QMI_EOTI },
};
struct vayu_ipa_filter_notify {
	uint32_t source_pipe_index; uint16_t install_status;
	uint32_t filter_index_count; struct vayu_ipa_filter_index filter_index[VAYU_IPA_MAX_FILTERS];
	uint8_t rule_id_valid; uint32_t rule_id_count; uint32_t rule_id[VAYU_IPA_MAX_FILTERS];
};
static const struct qmi_elem_info vayu_ipa_filter_notify_ei[] = {
	F_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_notify, source_pipe_index, 0x01),
	F_EI(QMI_UNSIGNED_2_BYTE, struct vayu_ipa_filter_notify, install_status, 0x02),
	{ .data_type=QMI_DATA_LEN, .elem_len=1, .elem_size=sizeof(uint8_t), .array_type=NO_ARRAY, .tlv_type=0x03, .offset=offsetof(struct vayu_ipa_filter_notify, filter_index_count) },
	{ .data_type=QMI_STRUCT, .elem_len=VAYU_IPA_MAX_FILTERS, .elem_size=sizeof(struct vayu_ipa_filter_index), .array_type=VAR_LEN_ARRAY, .tlv_type=0x03, .offset=offsetof(struct vayu_ipa_filter_notify, filter_index), .ei_array=vayu_ipa_filter_index_ei },
	F_OPT(struct vayu_ipa_filter_notify, rule_id_valid, 0x17),
	{ .data_type=QMI_DATA_LEN, .elem_len=1, .elem_size=sizeof(uint8_t), .array_type=NO_ARRAY, .tlv_type=0x17, .offset=offsetof(struct vayu_ipa_filter_notify, rule_id_count) },
	{ .data_type=QMI_UNSIGNED_4_BYTE, .elem_len=VAYU_IPA_MAX_FILTERS, .elem_size=sizeof(uint32_t), .array_type=VAR_LEN_ARRAY, .tlv_type=0x17, .offset=offsetof(struct vayu_ipa_filter_notify, rule_id) },
	{ .data_type=QMI_EOTI },
};
struct vayu_ipa_filter_notify_response { struct vayu_ipa_filter_result result; };
static const struct qmi_elem_info vayu_ipa_filter_notify_response_ei[] = {
	F_STRUCT(struct vayu_ipa_filter_notify_response, result, 0x02, vayu_ipa_filter_result_ei),
	{ .data_type=QMI_EOTI },
};
#undef F_STRUCT
#undef F_OPT
#undef F_EI
#endif
