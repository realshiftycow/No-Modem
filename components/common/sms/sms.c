/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "sms.h"

#include <errno.h>
#include <string.h>

size_t nr_bcd(uint8_t *out, const char *digits, size_t n)
{
	for (size_t i = 0; i < n; i += 2) out[i / 2] = (uint8_t)((i + 1 < n ? digits[i + 1] & 15 : 15) << 4 | (digits[i] & 15));
	return (n + 1) / 2;
}

void nr_digits(const uint8_t *bcd, size_t digits, char *out)
{
	for (size_t i = 0; i < digits; i++) {
		const unsigned d = bcd[i / 2] >> (i % 2 ? 4 : 0) & 15;
		if (d > 9) digits = i;
		else out[i] = (char)('0' + d);
	}
	out[digits] = '\0';
}

enum { sms_pd = 9, cp_data = 1, cp_ack = 4, cp_error = 16 };

/* TS 23.038 6.2.1 GSM 7-bit default alphabet -> Unicode BMP code point (0x1b is the extension escape). */
static const uint16_t gsm7_uni[128] = {
	0x0040, 0x00a3, 0x0024, 0x00a5, 0x00e8, 0x00e9, 0x00f9, 0x00ec,
	0x00f2, 0x00c7, 0x000a, 0x00d8, 0x00f8, 0x000d, 0x00c5, 0x00e5,
	0x0394, 0x005f, 0x03a6, 0x0393, 0x039b, 0x03a9, 0x03a0, 0x03a8,
	0x03a3, 0x0398, 0x039e, 0x001b, 0x00c6, 0x00e6, 0x00df, 0x00c9,
	0x0020, 0x0021, 0x0022, 0x0023, 0x00a4, 0x0025, 0x0026, 0x0027,
	0x0028, 0x0029, 0x002a, 0x002b, 0x002c, 0x002d, 0x002e, 0x002f,
	0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
	0x0038, 0x0039, 0x003a, 0x003b, 0x003c, 0x003d, 0x003e, 0x003f,
	0x00a1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
	0x0048, 0x0049, 0x004a, 0x004b, 0x004c, 0x004d, 0x004e, 0x004f,
	0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
	0x0058, 0x0059, 0x005a, 0x00c4, 0x00d6, 0x00d1, 0x00dc, 0x00a7,
	0x00bf, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
	0x0068, 0x0069, 0x006a, 0x006b, 0x006c, 0x006d, 0x006e, 0x006f,
	0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
	0x0078, 0x0079, 0x007a, 0x00e4, 0x00f6, 0x00f1, 0x00fc, 0x00e0,
};

/* TS 23.038 6.2.1.1 GSM 7-bit extension table (preceded by 0x1b). */
static uint16_t gsm7_ext_uni(uint8_t v)
{
	switch (v) {
	case 0x0a: return 0x000c;
	case 0x14: return '^';
	case 0x28: return '{';
	case 0x29: return '}';
	case 0x2f: return '\\';
	case 0x3c: return '[';
	case 0x3d: return '~';
	case 0x3e: return ']';
	case 0x40: return '|';
	case 0x65: return 0x20ac; /* Euro sign */
	default: return ' ';
	}
}

/* Encode one Unicode code point into GSM-7: returns 1 (basic, *out = code), 2 (ext, *out = ext code), or 0 (needs UCS-2). */
static int uni_to_gsm7(uint32_t cp, uint8_t *out)
{
	if (cp == 0x20ac) { *out = 0x65; return 2; }
	switch (cp) {
	case '^':  *out = 0x14; return 2;
	case '{':  *out = 0x28; return 2;
	case '}':  *out = 0x29; return 2;
	case '\\': *out = 0x2f; return 2;
	case '[':  *out = 0x3c; return 2;
	case '~':  *out = 0x3d; return 2;
	case ']':  *out = 0x3e; return 2;
	case '|':  *out = 0x40; return 2;
	case 0x0c: *out = 0x0a; return 2;
	default: break;
	}
	if (cp > 0xffffU) return 0;
	for (unsigned i = 0; i < 128; i++) {
		if (i != 0x1b && gsm7_uni[i] == (uint16_t)cp) {
			*out = (uint8_t)i;
			return 1;
		}
	}
	return 0;
}

/* Decode one UTF-8 code point from *sp; returns 0 at end of string, 0xfffd on malformed bytes. */
static uint32_t next_utf8(const char **sp)
{
	const uint8_t *s = (const uint8_t *)*sp;
	if (!s[0]) return 0;
	if (s[0] < 0x80) { *sp += 1; return s[0]; }
	if ((s[0] & 0xe0) == 0xc0 && (s[1] & 0xc0) == 0x80) {
		const uint32_t cp = ((uint32_t)(s[0] & 0x1f) << 6) | (s[1] & 0x3f);
		*sp += 2;
		return cp >= 0x80 ? cp : 0xfffd;
	}
	if ((s[0] & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) {
		const uint32_t cp = ((uint32_t)(s[0] & 0x0f) << 12) | ((uint32_t)(s[1] & 0x3f) << 6) | (s[2] & 0x3f);
		*sp += 3;
		return cp >= 0x800 && (cp < 0xd800 || cp > 0xdfff) ? cp : 0xfffd;
	}
	if ((s[0] & 0xf8) == 0xf0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80) {
		const uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3f) << 12) |
				    ((uint32_t)(s[2] & 0x3f) << 6) | (s[3] & 0x3f);
		*sp += 4;
		return cp >= 0x10000 && cp <= 0x10ffff ? cp : 0xfffd;
	}
	*sp += 1;
	return 0xfffd;
}

static void put_utf8(char **out, char *end, uint32_t cp)
{
	if (cp < 0x80) {
		if (*out + 1 < end) *(*out)++ = (char)cp;
	} else if (cp < 0x800) {
		if (*out + 2 < end) {
			*(*out)++ = (char)(0xc0 | (cp >> 6));
			*(*out)++ = (char)(0x80 | (cp & 0x3f));
		}
	} else if (cp < 0x10000) {
		if (*out + 3 < end) {
			*(*out)++ = (char)(0xe0 | (cp >> 12));
			*(*out)++ = (char)(0x80 | ((cp >> 6) & 0x3f));
			*(*out)++ = (char)(0x80 | (cp & 0x3f));
		}
	} else if (cp <= 0x10ffff) {
		if (*out + 4 < end) {
			*(*out)++ = (char)(0xf0 | (cp >> 18));
			*(*out)++ = (char)(0x80 | ((cp >> 12) & 0x3f));
			*(*out)++ = (char)(0x80 | ((cp >> 6) & 0x3f));
			*(*out)++ = (char)(0x80 | (cp & 0x3f));
		}
	}
}

static void unpack_gsm7(const uint8_t *p, size_t p_bytes, unsigned from_septet, unsigned count, char *out, size_t out_cap)
{
	char *w = out, *const end = out + out_cap;
	bool esc = false;
	for (unsigned at = from_septet; at < count; at++) {
		const unsigned bit = 7U * at, byte = bit / 8U, shift = bit % 8U;
		if (byte >= p_bytes) break;
		const unsigned lo = p[byte];
		const unsigned hi = shift > 1 && byte + 1 < p_bytes ? (unsigned)p[byte + 1] << 8 : 0U;
		const uint8_t v = (uint8_t)(((lo | hi) >> shift) & 127U);
		if (esc) {
			put_utf8(&w, end, gsm7_ext_uni(v));
			esc = false;
		} else if (v == 0x1b) {
			esc = true;
		} else {
			put_utf8(&w, end, gsm7_uni[v]);
		}
	}
	if (out_cap) *w = '\0';
}

static size_t address(const char *number, bool semi_octets, uint8_t *out)	/* its length in digits (TPDU) or octets (RP) */
{
	const bool plus = number[0] == '+';
	const size_t n = strlen(number + plus);
	out[1] = plus ? 0x91 : 0x81;
	const size_t bytes = nr_bcd(out + 2, number + plus, n);
	out[0] = (uint8_t)(semi_octets ? n : 1 + bytes);
	return 2 + bytes;
}

/* All before the text of user bytes: returns where that goes, NULL: no room. */
static uint8_t *text_head(bool from_cell, uint8_t ti, uint8_t ref, const char *center, const char *number, const uint8_t kind[3], size_t user, uint8_t *out, size_t capacity)
{
	if (strlen(number) > 20 || strlen(center) > 20 || capacity < 3 + 2 + 14 + 1 + 24 + user) return NULL;
	uint8_t *p = out;
	*p++ = (uint8_t)(ti << 4 | sms_pd), *p++ = cp_data, p++;
	*p++ = from_cell, *p++ = ref;			/* RP-DATA */
	if (!from_cell) *p++ = 0;			/* from: nobody */
	p += address(center, false, p);
	if (from_cell) *p++ = 0;			/* to: nobody */
	uint8_t *const tpdu = ++p;
	*p++ = (from_cell ? 4 : 1) | kind[0];		/* DELIVER, no more to come; SUBMIT, no time limit */
	if (!from_cell) *p++ = ref;
	p += address(number, true, p);
	*p++ = kind[1], *p++ = kind[2];
	if (from_cell) memcpy(p, (const uint8_t[]){0x62, 0x21, 0x42, 0, 0, 0, 0}, 7), p += 7;	/* a time: the cell has no clock */
	tpdu[-1] = (uint8_t)(p + 1 + user - tpdu);
	out[2] = (uint8_t)(p + 1 + user - out - 3);
	return p;
}

size_t nr_text_forward(const struct nr_text *t, const char *from, uint8_t *out, size_t capacity)
{
	uint8_t *const p = text_head(true, 0, 0, "0", from, (const uint8_t[]){t->header, t->protocol, t->coding}, t->user_size - 1U, out, capacity);
	return p ? memcpy(p, t->user, t->user_size), (size_t)(p - out) + t->user_size : 0;
}

size_t nr_text_write(bool from_cell, uint8_t ti, uint8_t ref, const char *center, const char *number, const char *text, uint8_t *out, size_t capacity)
{
	/* Try GSM-7 (including TS 23.038 0x1b extensions) first; fall back to UCS-2 (DCS 0x08) for other Unicode (e.g. Polish, emoji). */
	uint8_t septets[160];
	size_t n_septets = 0;
	bool gsm7_ok = true;
	const char *s = text;
	uint32_t cp;
	while ((cp = next_utf8(&s)) != 0) {
		uint8_t code = 0;
		const int need = uni_to_gsm7(cp, &code);
		if (!need || n_septets + (size_t)need > sizeof(septets)) {
			gsm7_ok = false;
			break;
		}
		if (need == 2) septets[n_septets++] = 0x1b;
		septets[n_septets++] = code;
	}
	if (gsm7_ok) {
		const size_t packed = (7 * n_septets + 7) / 8;
		uint8_t *p = text_head(from_cell, ti, ref, center, number, (const uint8_t[3]){0}, packed, out, capacity);
		if (!p) return 0;
		*p++ = (uint8_t)n_septets;
		memset(p, 0, packed);
		for (size_t i = 0, bit = 0; i < n_septets; i++, bit += 7) {
			const unsigned v = (unsigned)septets[i] << (bit % 8);
			p[bit / 8] |= (uint8_t)v;
			if (v >> 8) p[bit / 8 + 1] |= (uint8_t)(v >> 8);
		}
		return (size_t)(p - out) + packed;
	}
	uint8_t ucs2[140];
	size_t n_bytes = 0;
	s = text;
	while ((cp = next_utf8(&s)) != 0) {
		if (cp < 0x10000U) {
			if (n_bytes + 2 > sizeof(ucs2)) return 0;
			ucs2[n_bytes++] = (uint8_t)(cp >> 8);
			ucs2[n_bytes++] = (uint8_t)(cp & 0xffU);
		} else {
			if (n_bytes + 4 > sizeof(ucs2)) return 0;
			cp -= 0x10000U;
			const uint16_t hi = (uint16_t)(0xd800U | (cp >> 10));
			const uint16_t lo = (uint16_t)(0xdc00U | (cp & 0x3ffU));
			ucs2[n_bytes++] = (uint8_t)(hi >> 8);
			ucs2[n_bytes++] = (uint8_t)(hi & 0xffU);
			ucs2[n_bytes++] = (uint8_t)(lo >> 8);
			ucs2[n_bytes++] = (uint8_t)(lo & 0xffU);
		}
	}
	uint8_t *p = text_head(from_cell, ti, ref, center, number, (const uint8_t[3]){0, 0, 0x08}, n_bytes, out, capacity);
	if (!p) return 0;
	*p++ = (uint8_t)n_bytes;
	memcpy(p, ucs2, n_bytes);
	return (size_t)(p - out) + n_bytes;
}

size_t nr_text_answer(bool from_cell, uint8_t kind, uint8_t ti, uint8_t ref, uint8_t cause, uint8_t out[7])
{
	out[0] = (uint8_t)((ti ^ 8) << 4 | sms_pd);	/* the flag: the other side began */
	out[1] = kind == NR_TEXT_CP_ACK ? cp_ack : cp_data;
	if (kind == NR_TEXT_CP_ACK) return 2;
	out[2] = cause ? 4 : 2;
	out[3] = (from_cell ? 3 : 2) + (cause ? 2 : 0);	/* RP-ACK, RP-ERROR */
	out[4] = ref, out[5] = 1, out[6] = cause;
	return cause ? 7 : 5;
}

void nr_text_read(bool from_cell, const uint8_t *cp, size_t n, struct nr_text *t)
{
	memset(t, 0, sizeof(*t));
	if (n < 2 || (cp[0] & 15) != sms_pd) return;
	t->ti = cp[0] >> 4;
	if (cp[1] == cp_ack) t->kind = NR_TEXT_CP_ACK;
	if (cp[1] == cp_error) t->kind = NR_TEXT_FAILED;
	if (cp[1] != cp_data || n < 5 || cp[2] > n - 3 || cp[2] < 2) return;
	const uint8_t *p = cp + 3, *const end = p + cp[2];
	const unsigned type = *p++ & 7;
	t->ref = *p++;
	if (type == (from_cell ? 3 : 2)) t->kind = NR_TEXT_REPORT;
	if (type == (from_cell ? 5 : 4)) t->kind = NR_TEXT_FAILED;
	if (type != from_cell) return;
	for (unsigned i = 0; i < 2; i++) if (p < end) p += 1 + *p;	/* from, to */
	if (p >= end || end - p - 1 < *p || *p < 8) return;
	p++;
	const uint8_t first = *p++;
	if ((first & 3) != !from_cell) return;		/* DELIVER, SUBMIT */
	if (!from_cell) p++;
	if (end - p < 2) return;
	const unsigned digits = *p++;
	const unsigned ton = *p++ & 0x70U;
	const unsigned addr_bytes = (digits + 1U) / 2U;
	if (end - p < (ptrdiff_t)(addr_bytes + 3U)) return;
	if (ton == 0x50U) { /* TS 23.040 9.1.2.5 alphanumeric sender: GSM-7 packed in digits semi-octets */
		const unsigned chars = (digits * 4U) / 7U;
		unpack_gsm7(p, addr_bytes, 0, chars, t->number, sizeof(t->number));
	} else {
		const bool plus = ton == 0x10U && digits > 0;
		if (digits + plus > 20U) return;
		if (plus) t->number[0] = '+';
		nr_digits(p, digits, t->number + plus);
	}
	p += addr_bytes;
	t->protocol = *p++;
	const unsigned coding = t->coding = *p, after = from_cell ? 7 : (first >> 3 & 3) == 2 ? 1 : first >> 3 & 3 ? 7 : 0;	/* the time */
	if (end - p < (int)after + 2) return;
	p += 1 + after;
	t->user = p, t->header = first & 0x40;
	unsigned size = *p++, at = 0;
	const bool wide = (coding & 0xec) == 8, octets = wide || (coding & (coding < 0xf0 ? 0xcc : 4)) == 4;	/* 16 bit letters; no letters */
	const unsigned user = octets ? size : (7 * size + 7) / 8;
	if (user > (size_t)(end - p) || user > 140) return;
	if ((first & 0x40) && user > 0) { /* UDH (TS 23.040 9.2.3.24): skip header and extract concatenated SMS metadata */
		const unsigned udhl = p[0];
		if (1U + udhl > user) return;
		for (unsigned pos = 1U; pos + 2U <= 1U + udhl; ) {
			const uint8_t iei = p[pos], ielen = p[pos + 1U];
			pos += 2U;
			if (pos + ielen > 1U + udhl) break;
			if (iei == 0x00 && ielen == 3U) {
				t->concat_ref = p[pos];
				t->concat_total = p[pos + 1U];
				t->concat_part = p[pos + 2U];
			} else if (iei == 0x08 && ielen == 4U) {
				t->concat_ref = (uint16_t)((unsigned)p[pos] << 8 | p[pos + 1U]);
				t->concat_total = p[pos + 2U];
				t->concat_part = p[pos + 3U];
			}
			pos += ielen;
		}
		at = octets ? 1U + udhl : ((1U + udhl) * 8U + 6U) / 7U;
	}
	t->user_size = (uint8_t)(1 + user);
	t->kind = NR_TEXT_MESSAGE;
	if (wide) {
		char *out = t->text, *const end_out = t->text + sizeof(t->text);
		for (; at + 1 < size; at += 2) {
			uint32_t u = (uint32_t)((unsigned)p[at] << 8 | p[at + 1]);
			if (u >= 0xd800U && u <= 0xdbffU && at + 3 < size) {
				const uint32_t lo = (uint32_t)((unsigned)p[at + 2] << 8 | p[at + 3]);
				if (lo >= 0xdc00U && lo <= 0xdfffU) {
					u = 0x10000U + ((u - 0xd800U) << 10) + (lo - 0xdc00U);
					at += 2;
				}
			}
			put_utf8(&out, end_out, u);
		}
		*out = '\0';
		return;
	}
	if (!octets) unpack_gsm7(p, user, at, size, t->text, sizeof(t->text));
}

/* The cell's side */

static bool same(const char *a, const char *b) { return a && b && *a && !strcmp(a + (a[0] == '+'), b + (b[0] == '+')); }

int nr_post_box(const struct nr_post *o, const char *number)
{
	for (unsigned i = 0; o->boxes && i < o->count; i++) if (same(o->boxes[i].number, number)) return (int)i;
	return -ENOENT;
}

int nr_post_text(const struct nr_post *o, const char *to, const char *from, const char *text)
{
	const int i = nr_post_box(o, to);
	if (i < 0) return i;
	struct nr_box *const b = &o->boxes[i];
	if (b->size) return -EBUSY;
	b->size = (uint8_t)nr_text_write(true, 0, 0, "0", from, text, b->cp, sizeof(b->cp));
	return b->size ? i : -EINVAL;
}

char *nr_post_typed(uint8_t ch, char **to)
{
	static char line[180];
	static size_t len;
	if (ch != '\r' && ch != '\n') {
		if (len < sizeof(line) - 1) line[len++] = (char)ch;
		return NULL;
	}
	line[len] = 0, len = 0;
	char *const text = line[0] == 't' && line[1] == ' ' ? strchr(line + 2, ' ') : NULL;
	if (text) *text = 0, *to = line + 2;
	return text ? text + 1 : NULL;
}

/* 0, or why not (24.011 8.2.5.4). */
static uint8_t post(const struct nr_post *o, unsigned who, const struct nr_text *t, int *to)
{
	*to = nr_post_box(o, t->number);
	if (*to < 0 && !same(o->console, t->number)) return 1;		/* no such number */
	if (*to < 0) return o->text_in ? o->text_in(o->context, who, t->number, t->text) : (void)0, 0;
	struct nr_box *const b = &o->boxes[*to];
	if (b->size) return 41;						/* one is there: later */
	b->size = (uint8_t)nr_text_forward(t, o->boxes[who].number, b->cp, sizeof(b->cp));
	return b->size ? 0 : 111;
}

int nr_post_up(const struct nr_post *o, unsigned who, bool *texting, const uint8_t *cp, size_t n, uint8_t out[2][8], int *to)
{
	struct nr_text t;
	int answers = 0;
	*to = -1;
	nr_text_read(false, cp, n, &t);
	if (t.kind == NR_TEXT_NONE) return -ENOTSUP;
	if (t.kind == NR_TEXT_CP_ACK) return 0;
	if (cp[1] == cp_data) out[0][0] = (uint8_t)nr_text_answer(true, NR_TEXT_CP_ACK, t.ti, 0, 0, out[0] + 1), answers = 1;
	if (t.kind == NR_TEXT_REPORT && *texting) o->boxes[who].size = 0, *texting = false;
	if (t.kind != NR_TEXT_MESSAGE) return answers;
	out[1][0] = (uint8_t)nr_text_answer(true, NR_TEXT_REPORT, t.ti, t.ref, post(o, who, &t, to), out[1] + 1);
	return 2;
}
