/*
 * Bounded decoder/cache contract for modem -> AP QMI IPA INSTALL_FILTER_RULE
 * (service 0x31, message 0x23), matching vayu-r-oss IPA 4.1.
 */
#ifndef _SYS_VAYU_IPA_FILTER_H_
#define _SYS_VAYU_IPA_FILTER_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#define VAYU_IPA_FILTER_MESSAGE          0x0023
#define VAYU_IPA_MAX_FILTERS             35
#define VAYU_IPA_FILTER_EQ_SLOTS         2

/* SM8150 MPSS puts raw enum ipa_ip_type / enum ipa_flt_action on 0x23 (rmnet_ipa copies them directly). */
#define VAYU_IPA_QMI_IP_V4               0
#define VAYU_IPA_QMI_IP_V6               1
#define VAYU_IPA_QMI_ACTION_ROUTING      0
#define VAYU_IPA_QMI_ACTION_SRC_NAT      1
#define VAYU_IPA_QMI_ACTION_DST_NAT      2
#define VAYU_IPA_QMI_ACTION_EXCEPTION    3

struct vayu_ipa_eq_range16 { uint8_t offset; uint16_t low, high; };
struct vayu_ipa_eq_mask32 { uint8_t offset; uint32_t mask, value; };
struct vayu_ipa_eq16 { uint8_t offset; uint16_t value; };
struct vayu_ipa_eq32 { uint8_t offset; uint32_t value; };
struct vayu_ipa_eq_mask128 { uint8_t offset; uint8_t mask[16], value[16]; };

struct vayu_ipa_filter_eq {
	uint16_t bitmap;
	uint8_t tos_present, tos;
	uint8_t protocol_present, protocol;
	uint8_t range16_count;
	struct vayu_ipa_eq_range16 range16[VAYU_IPA_FILTER_EQ_SLOTS];
	uint8_t offset_mask32_count;
	struct vayu_ipa_eq_mask32 offset_mask32[VAYU_IPA_FILTER_EQ_SLOTS];
	uint8_t traffic_class_present, traffic_class;
	uint8_t flow_present;
	uint32_t flow;
	uint8_t ihl_eq16_present;
	struct vayu_ipa_eq16 ihl_eq16;
	uint8_t ihl_eq32_present;
	struct vayu_ipa_eq32 ihl_eq32;
	uint8_t ihl_mask32_count;
	struct vayu_ipa_eq_mask32 ihl_mask32[VAYU_IPA_FILTER_EQ_SLOTS];
	uint8_t offset_mask128_count;
	struct vayu_ipa_eq_mask128 offset_mask128[VAYU_IPA_FILTER_EQ_SLOTS];
	uint8_t metadata_mask32_present;
	struct vayu_ipa_eq_mask32 metadata_mask32;
	uint8_t fragment_present;
};

struct vayu_ipa_filter_rule {
	int32_t ip_type;
	struct vayu_ipa_filter_eq eq;
	int32_t action;
	uint8_t route_table_index_valid;
	uint32_t route_table_index;
	uint8_t mux_id_valid;
	uint32_t mux_id;
	uint32_t rule_id;
	uint8_t hashable;
};

struct vayu_ipa_filter_set {
	uint32_t count;
	struct vayu_ipa_filter_rule rules[VAYU_IPA_MAX_FILTERS];
	uint8_t source_pipe_index_valid;
	uint32_t source_pipe_index;
	uint8_t num_ipv4_filters_valid;
	uint32_t num_ipv4_filters;
	uint8_t num_ipv6_filters_valid;
	uint32_t num_ipv6_filters;
	uint32_t xlat_indices_count;
	uint32_t xlat_indices[VAYU_IPA_MAX_FILTERS];
	uint32_t firewall_indices_count;
	uint32_t firewall_indices[VAYU_IPA_MAX_FILTERS];
};

enum vayu_ipa_filter_parse_result {
	VAYU_IPA_FILTER_PARSE_OK = 0,
	VAYU_IPA_FILTER_PARSE_SHORT,
	VAYU_IPA_FILTER_PARSE_HEADER,
	VAYU_IPA_FILTER_PARSE_TLV,
	VAYU_IPA_FILTER_PARSE_DUPLICATE_TLV,
	VAYU_IPA_FILTER_PARSE_LEGACY_FORMAT,
	VAYU_IPA_FILTER_PARSE_EX2_FORMAT,
	VAYU_IPA_FILTER_PARSE_NO_EX_LIST,
	VAYU_IPA_FILTER_PARSE_EMPTY,
	VAYU_IPA_FILTER_PARSE_DECODE,
	VAYU_IPA_FILTER_PARSE_TOO_MANY,
	VAYU_IPA_FILTER_PARSE_BOOLEAN,
	VAYU_IPA_FILTER_PARSE_IP_TYPE,
	VAYU_IPA_FILTER_PARSE_ACTION,
	VAYU_IPA_FILTER_PARSE_ROUTE,
	VAYU_IPA_FILTER_PARSE_MUX,
	VAYU_IPA_FILTER_PARSE_RULE_ID,
	VAYU_IPA_FILTER_PARSE_EQ_COUNT,
	VAYU_IPA_FILTER_PARSE_EQ_BITMAP,
	VAYU_IPA_FILTER_PARSE_EQ_VALUE,
	VAYU_IPA_FILTER_PARSE_SOURCE_PIPE,
	VAYU_IPA_FILTER_PARSE_IP_COUNTS,
	VAYU_IPA_FILTER_PARSE_INDEX,
};

enum vayu_ipa_filter_encode_result {
	VAYU_IPA_FILTER_ENCODE_OK = 0,
	VAYU_IPA_FILTER_ENCODE_INVALID,
	VAYU_IPA_FILTER_ENCODE_NO_SPACE,
};

enum vayu_ipa_filter_parse_result vayu_ipa_filter_parse(const void *, size_t,
    struct vayu_ipa_filter_set *);
const char *vayu_ipa_filter_parse_result_string(enum vayu_ipa_filter_parse_result);
enum vayu_ipa_filter_encode_result vayu_ipa_filter_encode_rule(
    const struct vayu_ipa_filter_rule *, uint16_t, void *, size_t, size_t *);

#endif
