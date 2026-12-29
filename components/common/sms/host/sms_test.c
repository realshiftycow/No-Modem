/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Host tests for components/common/sms: GSM-7 + extensions, UCS-2/UTF-8 (Polish, emoji), alphanumeric senders, UDH concat, malformed bounds. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "sms.h"

/* Build a raw CP-DATA(RP-DATA(SMS-DELIVER)) with custom TP-OA bytes, DCS, optional UDH, and raw UD payload. */
static size_t build_deliver(const uint8_t *oa, size_t oa_len, uint8_t dcs, const uint8_t *udh, size_t udh_len,
			    const uint8_t *payload, size_t payload_bytes, uint8_t udl, uint8_t *out)
{
	uint8_t *p = out;
	*p++ = 0x09; /* TI 0, PD 9 */
	*p++ = 0x01; /* CP-DATA */
	uint8_t *cp_len = p++;
	*p++ = 0x01; /* RP-DATA network -> MS */
	*p++ = 0x05; /* RP-MR */
	*p++ = 0x02; *p++ = 0x81; *p++ = 0x0f; /* RP-OA "0" */
	*p++ = 0x00; /* RP-DA */
	uint8_t *tpdu_len = p++;
	uint8_t *tpdu = p;
	*p++ = (uint8_t)(0x04 | (udh_len ? 0x40 : 0x00)); /* SMS-DELIVER + optional UDHI */
	memcpy(p, oa, oa_len);
	p += oa_len;
	*p++ = 0x00; /* TP-PID */
	*p++ = dcs;
	memset(p, 0, 7); p += 7; /* SCTS */
	*p++ = udl;
	if (udh_len) {
		*p++ = (uint8_t)udh_len;
		memcpy(p, udh, udh_len);
		p += udh_len;
	}
	memcpy(p, payload, payload_bytes);
	p += payload_bytes;
	*tpdu_len = (uint8_t)(p - tpdu);
	*cp_len = (uint8_t)(p - (cp_len + 1));
	return (size_t)(p - out);
}

static size_t pack_gsm7(const uint8_t *septets, size_t n, unsigned start_septet, uint8_t *out)
{
	const size_t total_septets = start_septet + n;
	const size_t bytes = (7 * total_septets + 7) / 8;
	const size_t skip_bytes = (7 * start_septet) / 8;
	uint8_t tmp[160] = {0};
	for (size_t i = 0; i < n; i++) {
		const size_t bit = 7 * (start_septet + i);
		const unsigned v = (unsigned)(septets[i] & 0x7fU) << (bit % 8);
		tmp[bit / 8] |= (uint8_t)v;
		if (v >> 8) tmp[bit / 8 + 1] |= (uint8_t)(v >> 8);
	}
	memcpy(out, tmp + skip_bytes, bytes - skip_bytes);
	return bytes - skip_bytes;
}

static void test_roundtrips(void)
{
	uint8_t cp[220];
	struct nr_text t;

	/* 1. Standard ASCII GSM-7 + international '+' number */
	size_t n = nr_text_write(true, 1, 7, "+48500000000", "+48600123456", "Hello @world $10_ok!", cp, sizeof(cp));
	assert(n > 0);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && t.ti == 1 && t.ref == 7 && t.coding == 0x00);
	assert(!strcmp(t.number, "+48600123456"));
	assert(!strcmp(t.text, "Hello @world $10_ok!"));
	assert(t.concat_ref == 0 && t.concat_part == 0 && t.concat_total == 0);

	/* 2. GSM-7 extensions (0x1b table): brackets, braces, Euro sign */
	const char *ext_msg = "[a] {b} ^c \\d ~e |f 10\xe2\x82\xac";
	n = nr_text_write(false, 2, 9, "0", "15550100", ext_msg, cp, sizeof(cp));
	assert(n > 0);
	nr_text_read(false, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && t.coding == 0x00);
	assert(!strcmp(t.number, "15550100"));
	assert(!strcmp(t.text, ext_msg));

	/* 3. Polish UTF-8 (auto UCS-2, DCS 0x08) */
	const char *pl = "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 g\xc4\x99\xc5\x9bl\xc4\x85 ja\xc5\xba\xc5\x84! \xc4\x84\xc4\x86\xc4\x98\xc5\x81\xc5\x83\xc3\x93\xc5\x9a\xc5\xb9\xc5\xbb";
	n = nr_text_write(true, 0, 3, "0", "+48123456789", pl, cp, sizeof(cp));
	assert(n > 0);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && t.coding == 0x08);
	assert(!strcmp(t.number, "+48123456789"));
	assert(!strcmp(t.text, pl));

	/* 4. Emoji / UTF-16 surrogate pairs (auto UCS-2) */
	const char *emoji = "Kod: 42 \xe2\x9c\x85\xf0\x9f\x93\xb1";
	n = nr_text_write(true, 0, 4, "0", "999", emoji, cp, sizeof(cp));
	assert(n > 0);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && t.coding == 0x08);
	assert(!strcmp(t.text, emoji));

	/* 5. Length limits: 160 ASCII ok, 161 rejected; 70 Polish chars ok, 71 rejected */
	char s160[162];
	memset(s160, 'A', 160); s160[160] = 0;
	assert(nr_text_write(true, 0, 0, "0", "123", s160, cp, sizeof(cp)) > 0);
	s160[160] = 'A'; s160[161] = 0;
	assert(nr_text_write(true, 0, 0, "0", "123", s160, cp, sizeof(cp)) == 0);

	char pl70[145] = "";
	for (int i = 0; i < 70; i++) strcat(pl70, "\xc5\xbc"); /* 70 x 'ż' */
	n = nr_text_write(true, 0, 0, "0", "123", pl70, cp, sizeof(cp));
	assert(n > 0);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && !strcmp(t.text, pl70));
	strcat(pl70, "\xc5\xbc"); /* 71st */
	assert(nr_text_write(true, 0, 0, "0", "123", pl70, cp, sizeof(cp)) == 0);
}

static void test_alphanumeric_senders(void)
{
	static const char *const names[] = {"InPost", "mBank", "ALERT RCB", "12345678901"};
	uint8_t cp[220];
	struct nr_text t;
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		const char *name = names[i];
		const size_t chars = strlen(name);
		uint8_t septets[11];
		for (size_t j = 0; j < chars; j++) septets[j] = (uint8_t)name[j];
		uint8_t oa[16];
		const size_t packed = pack_gsm7(septets, chars, 0, oa + 2);
		/* TS 23.040 9.1.2.5: Address-Length is number of useful semi-octets = ceil(chars * 7 / 4). */
		oa[0] = (uint8_t)((chars * 7 + 3) / 4);
		oa[1] = 0xd0; /* 1 | TON=101 (alphanumeric) | NPI=0000 */
		const uint8_t body_s[2] = {'O', 'K'};
		uint8_t body_p[4];
		const size_t body_b = pack_gsm7(body_s, 2, 0, body_p);
		const size_t n = build_deliver(oa, 2 + packed, 0x00, NULL, 0, body_p, body_b, 2, cp);
		nr_text_read(true, cp, n, &t);
		assert(t.kind == NR_TEXT_MESSAGE);
		assert(!strcmp(t.number, name));
		assert(!strcmp(t.text, "OK"));
	}
}

static void test_udh_concat(void)
{
	uint8_t cp[220], fwd[220];
	struct nr_text t, t2;

	/* 1. GSM-7 with 8-bit concat UDH (UDHL=5 -> 6 bytes = 48 bits -> 1 fill bit -> body starts at septet 7) */
	const uint8_t oa[] = {0x04, 0x81, 0x21, 0x43}; /* "1234" */
	const uint8_t udh8[] = {0x00, 0x03, 0x42, 0x03, 0x02}; /* IEI 0x00, len 3, ref 0x42, total 3, part 2 */
	const char *part_txt = "Part two!";
	uint8_t septets[16];
	for (size_t i = 0; i < strlen(part_txt); i++) septets[i] = (uint8_t)part_txt[i];
	/* UDH takes 6 bytes; packed starting at septet 7 (bit 49, byte 6 + 1 fill bit). */
	uint8_t payload[32] = {0};
	for (size_t i = 0; i < strlen(part_txt); i++) {
		const size_t bit = 7 * (7 + i);
		const unsigned v = (unsigned)septets[i] << (bit % 8);
		payload[bit / 8 - 6] |= (uint8_t)v;
		if (v >> 8) payload[bit / 8 - 6 + 1] |= (uint8_t)(v >> 8);
	}
	const size_t udl = 7 + strlen(part_txt);
	const size_t payload_bytes = (7 * udl + 7) / 8 - 6;
	size_t n = build_deliver(oa, sizeof(oa), 0x00, udh8, sizeof(udh8), payload, payload_bytes, (uint8_t)udl, cp);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE);
	assert(t.concat_ref == 0x42 && t.concat_total == 3 && t.concat_part == 2);
	assert(!strcmp(t.number, "1234"));
	assert(!strcmp(t.text, part_txt));

	/* 2. UCS-2 with 16-bit concat UDH (IEI 0x08, ref 0x1234, total 2, part 1) + Polish text + nr_text_forward */
	const uint8_t udh16[] = {0x08, 0x04, 0x12, 0x34, 0x02, 0x01};
	const uint8_t ucs2_pl[] = {0x01, 0x41, 0x00, 'o', 0x00, 'd', 0x01, 0x7a}; /* "Łodź" */
	const uint8_t udl_ucs2 = (uint8_t)(1 + sizeof(udh16) + sizeof(ucs2_pl));
	n = build_deliver(oa, sizeof(oa), 0x08, udh16, sizeof(udh16), ucs2_pl, sizeof(ucs2_pl), udl_ucs2, cp);
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_MESSAGE && t.coding == 0x08);
	assert(t.concat_ref == 0x1234 && t.concat_total == 2 && t.concat_part == 1);
	assert(!strcmp(t.text, "\xc5\x81od\xc5\xba"));

	/* Forward preserves UDH, coding and text */
	const size_t nf = nr_text_forward(&t, "+48999", fwd, sizeof(fwd));
	assert(nf > 0);
	nr_text_read(true, fwd, nf, &t2);
	assert(t2.kind == NR_TEXT_MESSAGE && t2.coding == 0x08);
	assert(t2.concat_ref == 0x1234 && t2.concat_total == 2 && t2.concat_part == 1);
	assert(!strcmp(t2.number, "+48999"));
	assert(!strcmp(t2.text, "\xc5\x81od\xc5\xba"));
}

static void test_malformed(void)
{
	uint8_t cp[220];
	struct nr_text t;
	const uint8_t oa[] = {0x04, 0x81, 0x21, 0x43};
	/* Malformed UDH whose length exceeds user data must fail cleanly without OOB read */
	const uint8_t bad_udh[] = {0x00, 0x03, 0x01, 0x02, 0x01};
	const size_t n = build_deliver(oa, sizeof(oa), 0x08, bad_udh, sizeof(bad_udh), (const uint8_t *)"\0A", 2, 8, cp);
	cp[n - 8] = 200; /* corrupt UDHL to 200 > user (8) */
	nr_text_read(true, cp, n, &t);
	assert(t.kind == NR_TEXT_NONE);

	/* Truncated inputs */
	for (size_t len = 0; len < n; len++) {
		nr_text_read(true, cp, len, &t);
		assert(t.kind != NR_TEXT_MESSAGE);
	}
}

int main(void)
{
	test_roundtrips();
	test_alphanumeric_senders();
	test_udh_concat();
	test_malformed();
	puts("SMS: PASS (GSM-7 + ext, UCS-2/UTF-8, emoji, alphanumeric OA, UDH concat, malformed)");
	return 0;
}
