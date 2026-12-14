/* Bounded Xiaomi IPA 4.1 QMI filter decoder and hardware rule encoder. */
#include <libkern/libkern.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/vayu_ipa_filter.h>

struct reader { const uint8_t *p; size_t left; bool ok; };
static uint8_t r8(struct reader *r) { if (r->left < 1) { r->ok = false; return 0; } r->left--; return *r->p++; }
static uint16_t r16(struct reader *r) { uint16_t v = r8(r); return v | (uint16_t)r8(r) << 8; }
static uint32_t r32(struct reader *r) { uint32_t v = r16(r); return v | (uint32_t)r16(r) << 16; }
static void rbytes(struct reader *r, uint8_t *p, size_t n) { while (n--) *p++ = r8(r); }

static void
decode_mask32(struct reader *r, struct vayu_ipa_eq_mask32 *v)
{
	v->offset = r8(r); v->mask = r32(r); v->value = r32(r);
}

static void
decode_rule(struct reader *r, struct vayu_ipa_filter_rule *rule)
{
	struct vayu_ipa_filter_eq *e = &rule->eq;

	rule->ip_type = (int32_t)r32(r);
	e->bitmap = r16(r);
	e->tos_present = r8(r); e->tos = r8(r);
	e->protocol_present = r8(r); e->protocol = r8(r);
	e->range16_count = r8(r);
	for (unsigned i = 0; i < 2; i++) {
		e->range16[i].offset = r8(r);
		e->range16[i].low = r16(r);
		e->range16[i].high = r16(r);
	}
	e->offset_mask32_count = r8(r);
	for (unsigned i = 0; i < 2; i++) decode_mask32(r, &e->offset_mask32[i]);
	e->traffic_class_present = r8(r); e->traffic_class = r8(r);
	e->flow_present = r8(r); e->flow = r32(r);
	e->ihl_eq16_present = r8(r); e->ihl_eq16.offset = r8(r); e->ihl_eq16.value = r16(r);
	e->ihl_eq32_present = r8(r); e->ihl_eq32.offset = r8(r); e->ihl_eq32.value = r32(r);
	e->ihl_mask32_count = r8(r);
	for (unsigned i = 0; i < 2; i++) decode_mask32(r, &e->ihl_mask32[i]);
	e->offset_mask128_count = r8(r);
	for (unsigned i = 0; i < 2; i++) {
		e->offset_mask128[i].offset = r8(r);
		rbytes(r, e->offset_mask128[i].mask, 16);
		rbytes(r, e->offset_mask128[i].value, 16);
	}
	e->metadata_mask32_present = r8(r); decode_mask32(r, &e->metadata_mask32);
	e->fragment_present = r8(r);
	rule->action = (int32_t)r32(r);
	rule->route_table_index_valid = r8(r); rule->route_table_index = r32(r);
	rule->mux_id_valid = r8(r); rule->mux_id = r32(r);
	rule->rule_id = r32(r); rule->hashable = r8(r);
}

static bool boolean(uint8_t v) { return v <= 1; }

static enum vayu_ipa_filter_parse_result
validate_rule(const struct vayu_ipa_filter_rule *rule)
{
	const struct vayu_ipa_filter_eq *e = &rule->eq;
	uint16_t bitmap = 0;

	if (!boolean(rule->route_table_index_valid) || !boolean(rule->mux_id_valid) ||
	    !boolean(rule->hashable) || !boolean(e->tos_present) ||
	    !boolean(e->protocol_present) || !boolean(e->traffic_class_present) ||
	    !boolean(e->flow_present) || !boolean(e->ihl_eq16_present) ||
	    !boolean(e->ihl_eq32_present) || !boolean(e->metadata_mask32_present) ||
	    !boolean(e->fragment_present)) return VAYU_IPA_FILTER_PARSE_BOOLEAN;
	if (rule->ip_type != VAYU_IPA_QMI_IP_V4 && rule->ip_type != VAYU_IPA_QMI_IP_V6)
		return VAYU_IPA_FILTER_PARSE_IP_TYPE;
	if (rule->action < VAYU_IPA_QMI_ACTION_ROUTING ||
	    rule->action > VAYU_IPA_QMI_ACTION_EXCEPTION)
		return VAYU_IPA_FILTER_PARSE_ACTION;
	if (rule->action == VAYU_IPA_QMI_ACTION_EXCEPTION) {
		if (rule->route_table_index_valid && rule->route_table_index != 0)
			return VAYU_IPA_FILTER_PARSE_ROUTE;
	} else if (!rule->route_table_index_valid || rule->route_table_index > 31) {
		return VAYU_IPA_FILTER_PARSE_ROUTE;
	}
	if (rule->route_table_index > 31) return VAYU_IPA_FILTER_PARSE_ROUTE;
	if (rule->mux_id_valid && rule->mux_id > 255) return VAYU_IPA_FILTER_PARSE_MUX;
	if (rule->rule_id == 0 || rule->rule_id >= 1023) return VAYU_IPA_FILTER_PARSE_RULE_ID;
	if (e->range16_count > 2 || e->offset_mask32_count > 2 || e->ihl_mask32_count > 2 ||
	    e->offset_mask128_count > 2) return VAYU_IPA_FILTER_PARSE_EQ_COUNT;
	if (e->flow > 0xfffff)
		return VAYU_IPA_FILTER_PARSE_EQ_VALUE;

	if (e->tos_present) bitmap |= 1u << 0;
	if (e->protocol_present) bitmap |= 1u << 1;
	if (e->traffic_class_present) bitmap |= 1u << 2;
	for (unsigned i = 0; i < e->offset_mask128_count; i++) bitmap |= 1u << (3 + i);
	for (unsigned i = 0; i < e->offset_mask32_count; i++) bitmap |= 1u << (5 + i);
	for (unsigned i = 0; i < e->ihl_mask32_count; i++) bitmap |= 1u << (7 + i);
	if (e->metadata_mask32_present) bitmap |= 1u << 9;
	for (unsigned i = 0; i < e->range16_count; i++) bitmap |= 1u << (10 + i);
	if (e->ihl_eq32_present) bitmap |= 1u << 12;
	if (e->ihl_eq16_present) bitmap |= 1u << 13;
	if (e->flow_present) bitmap |= 1u << 14;
	if (e->fragment_present) bitmap |= 1u << 15;
	if (bitmap != e->bitmap) return VAYU_IPA_FILTER_PARSE_EQ_BITMAP;
	return VAYU_IPA_FILTER_PARSE_OK;
}

static enum vayu_ipa_filter_parse_result
decode_indices(const uint8_t *p, size_t n, uint32_t *count, uint32_t *out)
{
	struct reader r = { .p = p, .left = n, .ok = true };
	uint32_t c = r8(&r);
	if (c > VAYU_IPA_MAX_FILTERS) return VAYU_IPA_FILTER_PARSE_TOO_MANY;
	if (n != 1 + (size_t)c * 4) return VAYU_IPA_FILTER_PARSE_DECODE;
	for (uint32_t i = 0; i < c; i++) out[i] = r32(&r);
	*count = c;
	return r.ok && r.left == 0 ? VAYU_IPA_FILTER_PARSE_OK : VAYU_IPA_FILTER_PARSE_DECODE;
}

enum vayu_ipa_filter_parse_result
vayu_ipa_filter_parse(const void *message, size_t length, struct vayu_ipa_filter_set *set)
{
	const uint8_t *m = message;
	uint32_t seen = 0, v4 = 0, v6 = 0;
	bool have_ex = false;

	if (message == NULL || set == NULL || length < 7) return VAYU_IPA_FILTER_PARSE_SHORT;
	memset(set, 0, sizeof(*set));
	if (m[0] != 0 || (uint16_t)(m[3] | m[4] << 8) != VAYU_IPA_FILTER_MESSAGE ||
	    (uint16_t)(m[5] | m[6] << 8) != length - 7) return VAYU_IPA_FILTER_PARSE_HEADER;
	for (size_t at = 7; at < length;) {
		uint8_t type;
		uint16_t size;
		uint32_t bit;
		const uint8_t *p;
		enum vayu_ipa_filter_parse_result result;

		if (length - at < 3) return VAYU_IPA_FILTER_PARSE_TLV;
		type = m[at]; size = (uint16_t)(m[at + 1] | m[at + 2] << 8); at += 3;
		if (size > length - at) return VAYU_IPA_FILTER_PARSE_TLV;
		p = m + at; at += size;
		if (type < 0x10 || type > 0x17) continue;
		bit = 1u << (type - 0x10);
		if (seen & bit) return VAYU_IPA_FILTER_PARSE_DUPLICATE_TLV;
		seen |= bit;
		switch (type) {
		case 0x10: return VAYU_IPA_FILTER_PARSE_LEGACY_FORMAT;
		case 0x11:
			if (size != 4) return VAYU_IPA_FILTER_PARSE_DECODE;
			set->source_pipe_index_valid = 1;
			set->source_pipe_index = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
			    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			break;
		case 0x12:
			if (size != 4) return VAYU_IPA_FILTER_PARSE_DECODE;
			set->num_ipv4_filters_valid = 1;
			set->num_ipv4_filters = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
			    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			break;
		case 0x13:
			if (size != 4) return VAYU_IPA_FILTER_PARSE_DECODE;
			set->num_ipv6_filters_valid = 1;
			set->num_ipv6_filters = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
			    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			break;
		case 0x14:
			result = decode_indices(p, size, &set->xlat_indices_count, set->xlat_indices);
			if (result != VAYU_IPA_FILTER_PARSE_OK) return result;
			break;
		case 0x15: {
			struct reader r = { .p = p, .left = size, .ok = true };
			uint32_t count = r8(&r);
			if (count == 0) return VAYU_IPA_FILTER_PARSE_EMPTY;
			if (count > VAYU_IPA_MAX_FILTERS) return VAYU_IPA_FILTER_PARSE_TOO_MANY;
			if (size != 1 + (size_t)count * 173) return VAYU_IPA_FILTER_PARSE_DECODE;
			set->count = count;
			for (uint32_t i = 0; i < count; i++) decode_rule(&r, &set->rules[i]);
			if (!r.ok || r.left != 0) return VAYU_IPA_FILTER_PARSE_DECODE;
			have_ex = true;
			break;
		}
		case 0x16: return VAYU_IPA_FILTER_PARSE_EX2_FORMAT;
		case 0x17:
			result = decode_indices(p, size, &set->firewall_indices_count,
			    set->firewall_indices);
			if (result != VAYU_IPA_FILTER_PARSE_OK) return result;
			break;
		}
	}
	if (!have_ex) return VAYU_IPA_FILTER_PARSE_NO_EX_LIST;
	if (set->source_pipe_index_valid && set->source_pipe_index != 2)
		return VAYU_IPA_FILTER_PARSE_SOURCE_PIPE;
	for (uint32_t i = 0; i < set->count; i++) {
		enum vayu_ipa_filter_parse_result result = validate_rule(&set->rules[i]);
		if (result != VAYU_IPA_FILTER_PARSE_OK) return result;
		for (uint32_t j = 0; j < i; j++)
			if (set->rules[j].rule_id == set->rules[i].rule_id)
				return VAYU_IPA_FILTER_PARSE_RULE_ID;
		if (set->rules[i].ip_type == VAYU_IPA_QMI_IP_V4) v4++; else v6++;
	}
	if ((set->num_ipv4_filters_valid && set->num_ipv4_filters != v4) ||
	    (set->num_ipv6_filters_valid && set->num_ipv6_filters != v6))
		return VAYU_IPA_FILTER_PARSE_IP_COUNTS;
	for (unsigned which = 0; which < 2; which++) {
		uint32_t count = which ? set->firewall_indices_count : set->xlat_indices_count;
		uint32_t *indices = which ? set->firewall_indices : set->xlat_indices;
		for (uint32_t i = 0; i < count; i++) {
			if (indices[i] >= set->count) return VAYU_IPA_FILTER_PARSE_INDEX;
			for (uint32_t j = 0; j < i; j++)
				if (indices[j] == indices[i]) return VAYU_IPA_FILTER_PARSE_INDEX;
		}
	}
	return VAYU_IPA_FILTER_PARSE_OK;
}

struct filter_writer { uint8_t *bytes; size_t capacity; bool ok; };
static void write_u8(struct filter_writer *w, size_t *at, uint8_t v) { if (*at >= w->capacity) { w->ok = false; return; } w->bytes[(*at)++] = v; }
static void write_u16(struct filter_writer *w, size_t *at, uint16_t v) { write_u8(w, at, (uint8_t)v); write_u8(w, at, (uint8_t)(v >> 8)); }
static void write_u32(struct filter_writer *w, size_t *at, uint32_t v) { write_u16(w, at, (uint16_t)v); write_u16(w, at, (uint16_t)(v >> 16)); }
static void write_u64_at(struct filter_writer *w, size_t at, uint64_t v) { for (unsigned i = 0; i < 8; i++) write_u8(w, &at, (uint8_t)(v >> (8 * i))); }
static size_t align8(size_t v) { return (v + 7) & ~(size_t)7; }

enum vayu_ipa_filter_encode_result
vayu_ipa_filter_encode_rule(const struct vayu_ipa_filter_rule *rule, uint16_t priority,
    void *buffer, size_t capacity, size_t *encoded_length)
{
	struct filter_writer writer = { .bytes = buffer, .capacity = capacity, .ok = true };
	const struct vayu_ipa_filter_eq *eq;
	size_t extra_at, rest_at, rest_start, length;
	unsigned extra_words;
	uint8_t hardware_action;
	uint64_t header;

	if (encoded_length != NULL) *encoded_length = 0;
	if (rule == NULL || buffer == NULL || encoded_length == NULL || priority > 1023 ||
	    validate_rule(rule) != VAYU_IPA_FILTER_PARSE_OK)
		return VAYU_IPA_FILTER_ENCODE_INVALID;
	if (capacity < 8) return VAYU_IPA_FILTER_ENCODE_NO_SPACE;
	memset(buffer, 0, capacity < 256 ? capacity : 256);
	eq = &rule->eq;
	extra_words = eq->tos_present + eq->protocol_present + eq->traffic_class_present +
	    eq->offset_mask128_count + eq->offset_mask32_count + eq->ihl_mask32_count +
	    eq->range16_count + eq->ihl_eq32_present + eq->ihl_eq16_present;
	extra_at = 8;
	rest_start = rest_at = 8 + (extra_words > 8 ? 16 : extra_words != 0 ? 8 : 0);
	if (eq->tos_present) write_u8(&writer, &extra_at, eq->tos);
	if (eq->protocol_present) write_u8(&writer, &extra_at, eq->protocol);
	if (eq->traffic_class_present) write_u8(&writer, &extra_at, eq->traffic_class);
	for (unsigned n = 0; n < eq->offset_mask128_count; n++) {
		const struct vayu_ipa_eq_mask128 *item = &eq->offset_mask128[n];
		write_u8(&writer, &extra_at, item->offset);
		for (unsigned i = 0; i < 8; i++) write_u8(&writer, &rest_at, item->mask[i]);
		for (unsigned i = 0; i < 8; i++) write_u8(&writer, &rest_at, item->value[i]);
		for (unsigned i = 8; i < 16; i++) write_u8(&writer, &rest_at, item->mask[i]);
		for (unsigned i = 8; i < 16; i++) write_u8(&writer, &rest_at, item->value[i]);
	}
	for (unsigned n = 0; n < eq->offset_mask32_count; n++) {
		write_u8(&writer, &extra_at, eq->offset_mask32[n].offset);
		write_u32(&writer, &rest_at, eq->offset_mask32[n].mask);
		write_u32(&writer, &rest_at, eq->offset_mask32[n].value);
	}
	for (unsigned n = 0; n < eq->ihl_mask32_count; n++) {
		write_u8(&writer, &extra_at, eq->ihl_mask32[n].offset);
		write_u32(&writer, &rest_at, eq->ihl_mask32[n].mask);
		write_u32(&writer, &rest_at, eq->ihl_mask32[n].value);
	}
	if (eq->metadata_mask32_present) {
		write_u32(&writer, &rest_at, eq->metadata_mask32.mask);
		write_u32(&writer, &rest_at, eq->metadata_mask32.value);
	}
	for (unsigned n = 0; n < eq->range16_count; n++) {
		write_u8(&writer, &extra_at, eq->range16[n].offset);
		write_u16(&writer, &rest_at, eq->range16[n].high);
		write_u16(&writer, &rest_at, eq->range16[n].low);
	}
	if (eq->ihl_eq32_present) { write_u8(&writer, &extra_at, eq->ihl_eq32.offset); write_u32(&writer, &rest_at, eq->ihl_eq32.value); }
	if (eq->ihl_eq16_present) { write_u8(&writer, &extra_at, eq->ihl_eq16.offset); write_u16(&writer, &rest_at, eq->ihl_eq16.value); write_u16(&writer, &rest_at, 0); }
	if (eq->flow_present) write_u32(&writer, &rest_at, eq->flow & 0xfffff);
	if (extra_at > rest_start) writer.ok = false;
	length = align8(rest_at);
	if (length > capacity) writer.ok = false;
	if (!writer.ok) return VAYU_IPA_FILTER_ENCODE_NO_SPACE;
	switch (rule->action) {
	case VAYU_IPA_QMI_ACTION_ROUTING: hardware_action = 0; break;
	case VAYU_IPA_QMI_ACTION_SRC_NAT: hardware_action = 1; break;
	case VAYU_IPA_QMI_ACTION_DST_NAT: hardware_action = 2; break;
	case VAYU_IPA_QMI_ACTION_EXCEPTION: hardware_action = 3; break;
	default: return VAYU_IPA_FILTER_ENCODE_INVALID;
	}
	header = (uint64_t)eq->bitmap | (uint64_t)hardware_action << 16 |
	    (uint64_t)rule->route_table_index << 21 | 1ULL << 26 |
	    (uint64_t)priority << 32 | (uint64_t)rule->rule_id << 48;
	write_u64_at(&writer, 0, header);
	if (!writer.ok) return VAYU_IPA_FILTER_ENCODE_NO_SPACE;
	*encoded_length = length;
	return VAYU_IPA_FILTER_ENCODE_OK;
}

const char *
vayu_ipa_filter_parse_result_string(enum vayu_ipa_filter_parse_result r)
{
	switch (r) {
	case VAYU_IPA_FILTER_PARSE_OK: return "ok";
	case VAYU_IPA_FILTER_PARSE_SHORT: return "short/null message";
	case VAYU_IPA_FILTER_PARSE_HEADER: return "wrong QMI header/message/length";
	case VAYU_IPA_FILTER_PARSE_TLV: return "truncated TLV";
	case VAYU_IPA_FILTER_PARSE_DUPLICATE_TLV: return "duplicate known TLV";
	case VAYU_IPA_FILTER_PARSE_LEGACY_FORMAT: return "legacy filter_spec_list is unsupported";
	case VAYU_IPA_FILTER_PARSE_EX2_FORMAT: return "IPA 4.5 ex2/pure-ack format is unsupported on IPA 4.1";
	case VAYU_IPA_FILTER_PARSE_NO_EX_LIST: return "no filter_spec_ex_list";
	case VAYU_IPA_FILTER_PARSE_EMPTY: return "empty filter_spec_ex_list is not an installed ruleset";
	case VAYU_IPA_FILTER_PARSE_DECODE: return "QMI decode failed";
	case VAYU_IPA_FILTER_PARSE_TOO_MANY: return "more than 35 rules/indices";
	case VAYU_IPA_FILTER_PARSE_BOOLEAN: return "non-boolean flag";
	case VAYU_IPA_FILTER_PARSE_IP_TYPE: return "invalid IP type";
	case VAYU_IPA_FILTER_PARSE_ACTION: return "invalid QMI action";
	case VAYU_IPA_FILTER_PARSE_ROUTE: return "missing/invalid route table index";
	case VAYU_IPA_FILTER_PARSE_MUX: return "invalid mux id";
	case VAYU_IPA_FILTER_PARSE_RULE_ID: return "invalid/duplicate 10-bit rule id";
	case VAYU_IPA_FILTER_PARSE_EQ_COUNT: return "equation count exceeds two";
	case VAYU_IPA_FILTER_PARSE_EQ_BITMAP: return "equation bitmap mismatch";
	case VAYU_IPA_FILTER_PARSE_EQ_VALUE: return "invalid equation value";
	case VAYU_IPA_FILTER_PARSE_SOURCE_PIPE: return "source pipe is not EP2";
	case VAYU_IPA_FILTER_PARSE_IP_COUNTS: return "IPv4/IPv6 count mismatch";
	case VAYU_IPA_FILTER_PARSE_INDEX: return "invalid/duplicate auxiliary index";
	}
	return "unknown filter parse error";
}
