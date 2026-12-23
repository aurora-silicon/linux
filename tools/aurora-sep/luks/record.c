// SPDX-License-Identifier: GPL-2.0-only
#include <endian.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "record.h"

bool record_valid(const struct apple_sep_ans_key *key)
{
	const struct apple_sep_ans_record *record = (const void *)key->record;
	size_t kek, vek;

	if (key->record_len < sizeof(*record) || key->record_len > sizeof(key->record) ||
	    memcmp(record->magic, APPLE_SEP_ANS_RECORD_MAGIC, sizeof(record->magic)) ||
	    le16toh(record->version) != APPLE_SEP_ANS_RECORD_VERSION || record->reserved)
		return false;
	kek = le16toh(record->kek_len);
	vek = le16toh(record->vek_len);
	return kek && kek <= APPLE_SEP_ANS_WRAPPED_MAX &&
	       vek && vek <= APPLE_SEP_ANS_WRAPPED_MAX &&
	       key->record_len == sizeof(*record) + kek + vek + APPLE_SEP_ANS_MAC_SIZE;
}

static bool record_mac(const struct apple_sep_ans_key *key,
		       unsigned char mac[APPLE_SEP_ANS_MAC_SIZE])
{
	unsigned char message[sizeof(APPLE_SEP_ANS_MAC_LABEL) + APPLE_SEP_ANS_RECORD_MAX];
	size_t body;

	if (!record_valid(key))
		return false;
	body = key->record_len - APPLE_SEP_ANS_MAC_SIZE;
	/* The label includes its NUL. */
	memcpy(message, APPLE_SEP_ANS_MAC_LABEL, sizeof(APPLE_SEP_ANS_MAC_LABEL));
	memcpy(message + sizeof(APPLE_SEP_ANS_MAC_LABEL), key->record, body);
	return HMAC(EVP_sha256(), key->secret, sizeof(key->secret), message,
		    sizeof(APPLE_SEP_ANS_MAC_LABEL) + body, mac, NULL);
}

bool record_sign(struct apple_sep_ans_key *key)
{
	unsigned char mac[APPLE_SEP_ANS_MAC_SIZE];

	if (!record_mac(key, mac))
		return false;
	memcpy(key->record + key->record_len - sizeof(mac), mac, sizeof(mac));
	return true;
}

bool record_placeholder(struct apple_sep_ans_key *key)
{
	struct apple_sep_ans_record *record = (void *)key->record;

	memset(key->record, 0, sizeof(key->record));
	memcpy(record->magic, APPLE_SEP_ANS_RECORD_MAGIC, sizeof(record->magic));
	record->version = htole16(APPLE_SEP_ANS_RECORD_VERSION);
	record->kek_len = htole16(APPLE_SEP_ANS_WRAPPED_MAX);
	record->vek_len = htole16(APPLE_SEP_ANS_WRAPPED_MAX);
	key->record_len = APPLE_SEP_ANS_RECORD_MAX;
	return record_sign(key);
}

bool record_mac_good(const struct apple_sep_ans_key *key)
{
	unsigned char mac[APPLE_SEP_ANS_MAC_SIZE];

	return record_mac(key, mac) &&
	       !CRYPTO_memcmp(mac, key->record + key->record_len - sizeof(mac), sizeof(mac));
}

char *record_encode(const struct apple_sep_ans_key *key)
{
	char *text = malloc(4 * ((key->record_len + 2) / 3) + 1);

	if (text)
		EVP_EncodeBlock((unsigned char *)text, key->record, key->record_len);
	return text;
}

bool record_decode(const char *text, struct apple_sep_ans_key *key)
{
	unsigned char raw[APPLE_SEP_ANS_RECORD_MAX + 3];
	size_t len = strlen(text), pad = 0;
	int got;

	memset(key->record, 0, sizeof(key->record));
	key->record_len = 0;
	if (!len || len % 4 || len / 4 * 3 > sizeof(raw))
		return false;
	while (pad < 2 && text[len - 1 - pad] == '=')
		pad++;
	/* EVP_DecodeBlock() skips blanks at both ends; none belong here. */
	if (strspn(text, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/") !=
	    len - pad)
		return false;
	got = EVP_DecodeBlock(raw, (const unsigned char *)text, len);
	if (got < 0 || got - pad > sizeof(key->record))
		return false;
	key->record_len = got - pad;
	memcpy(key->record, raw, key->record_len);
	return record_valid(key);
}
