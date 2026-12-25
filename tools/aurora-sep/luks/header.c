// SPDX-License-Identifier: GPL-2.0-only
#include <endian.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <json-c/json.h>
#include <openssl/evp.h>

#include "header.h"
#include "record.h"

#define TOKEN_VERSION	1
#define TOKEN_ID	0

/* The binary header, of which only these fields matter here. */
#define HDR_BIN_SIZE	4096
#define HDR_SIZE_AT	8
#define HDR_CSUM_AT	448
#define HDR_CSUM_LEN	64

int header_set_record(struct crypt_device *cd, const struct apple_sep_ans_key *key)
{
	struct json_object *token = json_object_new_object();
	char *text = record_encode(key);
	const char *json;
	int ret = -ENOMEM;

	if (token && text) {
		json_object_object_add(token, "type", json_object_new_string(HEADER_TOKEN));
		json_object_object_add(token, "keyslots", json_object_new_array());
		json_object_object_add(token, "version", json_object_new_int(TOKEN_VERSION));
		json_object_object_add(token, "key", json_object_new_string(text));
		json = json_object_to_json_string_ext(token, JSON_C_TO_STRING_PLAIN |
						      JSON_C_TO_STRING_NOSLASHESCAPE);
		ret = crypt_token_json_set(cd, TOKEN_ID, json);
	}
	free(text);
	json_object_put(token);
	return ret < 0 ? ret : 0;
}

static struct json_object *member(struct json_object *parent, const char *name,
				  enum json_type type)
{
	struct json_object *found;

	if (!parent || !json_object_object_get_ex(parent, name, &found) ||
	    !json_object_is_type(found, type))
		return NULL;
	return found;
}

static const char *text_of(struct json_object *parent, const char *name)
{
	struct json_object *found = member(parent, name, json_type_string);

	return found ? json_object_get_string(found) : "";
}

/* LUKS2 writes 64-bit numbers as decimal strings. */
static bool number_of(struct json_object *parent, const char *name, uint64_t *value)
{
	const char *text = text_of(parent, name);
	char *end;

	if (*text < '0' || *text > '9')
		return false;
	errno = 0;
	*value = strtoull(text, &end, 10);
	return !errno && !*end;
}

static bool checksum(uint8_t *copy, uint64_t size)
{
	memset(copy + HDR_CSUM_AT, 0, HDR_CSUM_LEN);
	return EVP_Digest(copy, size, copy + HDR_CSUM_AT, NULL, EVP_sha256(), NULL);
}

static bool has_requirement(struct json_object *root, const char *req)
{
	struct json_object *config = member(root, "config", json_type_object);
	struct json_object *reqs = member(config, "requirements", json_type_object);
	struct json_object *mandatory = member(reqs, "mandatory", json_type_array);
	size_t n;

	if (!mandatory)
		return false;
	n = json_object_array_length(mandatory);
	for (size_t i = 0; i < n; i++) {
		struct json_object *item = json_object_array_get_idx(mandatory, i);

		if (item && json_object_is_type(item, json_type_string) &&
		    !strcmp(json_object_get_string(item), req))
			return true;
	}
	return false;
}

bool header_is_migrating(struct crypt_device *cd)
{
	struct json_object *root;
	const char *text;
	bool migrating;

	if (crypt_dump_json(cd, &text, 0))
		return false;
	root = json_tokener_parse(text);
	migrating = has_requirement(root, HEADER_REQ_MIGRATING);
	json_object_put(root);
	return migrating;
}

static bool edit_header_copy(uint8_t *copy, uint64_t size,
			     bool (*mutate)(struct json_object *root, void *arg),
			     void *arg)
{
	struct json_object *root;
	char *area = (char *)copy + HDR_BIN_SIZE;
	uint8_t want[HDR_CSUM_LEN];
	const char *text;
	bool done = false;

	memcpy(want, copy + HDR_CSUM_AT, sizeof(want));
	/* As libcryptsetup makes them, the checksum is SHA-256. */
	if (!checksum(copy, size) || memcmp(want, copy + HDR_CSUM_AT, sizeof(want)) ||
	    area[size - HDR_BIN_SIZE - 1])
		return false;
	root = json_tokener_parse(area);
	if (!root || !mutate(root, arg))
		goto out;
	text = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN |
					      JSON_C_TO_STRING_NOSLASHESCAPE);
	if (!text || strlen(text) >= size - HDR_BIN_SIZE)
		goto out;
	memset(area, 0, size - HDR_BIN_SIZE);
	memcpy(area, text, strlen(text));
	done = checksum(copy, size);
out:
	json_object_put(root);
	return done;
}

static bool edit_both_headers(uint8_t *image, size_t size,
			      bool (*mutate)(struct json_object *root, void *arg),
			      void *arg)
{
	uint64_t len;

	if (size < 2 * HDR_BIN_SIZE || memcmp(image, "LUKS\xba\xbe\0\2", 8))
		return false;
	memcpy(&len, image + HDR_SIZE_AT, sizeof(len));
	len = be64toh(len);
	if (len <= HDR_BIN_SIZE || len > size / 2 ||
	    memcmp(image + len, "SKUL\xba\xbe\0\2", 8) ||
	    memcmp(image + HDR_SIZE_AT, image + len + HDR_SIZE_AT, sizeof(len)))
		return false;
	return edit_header_copy(image, len, mutate, arg) &&
	       edit_header_copy(image + len, len, mutate, arg);
}

static bool mutate_set_segment(struct json_object *root, void *arg)
{
	struct json_object *segments = member(root, "segments", json_type_object);
	struct json_object *segment = member(segments, "0", json_type_object);
	struct json_object *sector = member(segment, "sector_size", json_type_int);

	(void)arg;
	if (!sector || json_object_object_length(segments) != 1 ||
	    strcmp(text_of(segment, "type"), "crypt") ||
	    strcmp(text_of(segment, "encryption"), HEADER_CIPHER_AT_FIRST) ||
	    json_object_get_int(sector) != APPLE_SEP_ANS_SECTOR_SIZE)
		return false;
	json_object_object_add(segment, "encryption", json_object_new_string(HEADER_CIPHER));
	return true;
}

bool header_set_segment(uint8_t *image, size_t size)
{
	return edit_both_headers(image, size, mutate_set_segment, NULL);
}

static bool mutate_set_migrating(struct json_object *root, void *arg)
{
	bool mark = *(bool *)arg;
	struct json_object *config = member(root, "config", json_type_object);
	struct json_object *reqs, *mandatory, *next;

	if (!config)
		return false;
	reqs = member(config, "requirements", json_type_object);
	if (mark) {
		if (!reqs) {
			reqs = json_object_new_object();
			if (!reqs)
				return false;
			json_object_object_add(config, "requirements", reqs);
		}
		mandatory = member(reqs, "mandatory", json_type_array);
		if (!mandatory) {
			mandatory = json_object_new_array();
			if (!mandatory)
				return false;
			json_object_object_add(reqs, "mandatory", mandatory);
		}
		if (!has_requirement(root, HEADER_REQ_MIGRATING))
			json_object_array_add(mandatory,
					      json_object_new_string(HEADER_REQ_MIGRATING));
		return true;
	}
	if (!reqs)
		return true;
	mandatory = member(reqs, "mandatory", json_type_array);
	if (!mandatory)
		return true;
	next = json_object_new_array();
	if (!next)
		return false;
	for (size_t i = 0; i < json_object_array_length(mandatory); i++) {
		struct json_object *item = json_object_array_get_idx(mandatory, i);

		if (item && json_object_is_type(item, json_type_string) &&
		    !strcmp(json_object_get_string(item), HEADER_REQ_MIGRATING))
			continue;
		json_object_array_add(next, json_object_get(item));
	}
	if (json_object_array_length(next)) {
		json_object_object_add(reqs, "mandatory", next);
	} else {
		json_object_put(next);
		json_object_object_del(reqs, "mandatory");
		if (!json_object_object_length(reqs))
			json_object_object_del(config, "requirements");
	}
	return true;
}

bool header_set_migrating(uint8_t *image, size_t size, bool mark)
{
	return edit_both_headers(image, size, mutate_set_migrating, &mark);
}

static int read_segment(struct json_object *segments, struct volume *volume)
{
	struct json_object *segment = member(segments, "0", json_type_object);
	struct json_object *sector = member(segment, "sector_size", json_type_int);
	uint64_t iv_tweak;
	bool ours = false;

	if (!segments)
		return -EBADMSG;
	json_object_object_foreach(segments, name, value) {
		(void)name;
		ours |= !strcmp(text_of(value, "encryption"), HEADER_CIPHER);
	}
	if (!ours)
		return -ENOENT;
	/* cryptsetup reencrypt adds segments before it finds that it cannot go on. */
	if (json_object_object_length(segments) != 1)
		return -EUCLEAN;
	/* One whole volume, encrypted the one way there is. */
	if (!segment || !sector ||
	    json_object_get_int(sector) != APPLE_SEP_ANS_SECTOR_SIZE ||
	    strcmp(text_of(segment, "type"), "crypt") ||
	    !number_of(segment, "iv_tweak", &iv_tweak) || iv_tweak ||
	    json_object_object_get_ex(segment, "integrity", NULL))
		return -EPROTONOSUPPORT;
	if (!number_of(segment, "offset", &volume->offset) || !volume->offset ||
	    volume->offset % APPLE_SEP_ANS_SECTOR_SIZE)
		return -EBADMSG;
	volume->size = 0;
	if (strcmp(text_of(segment, "size"), "dynamic") &&
	    (!number_of(segment, "size", &volume->size) || !volume->size ||
	     volume->size % APPLE_SEP_ANS_SECTOR_SIZE))
		return -EBADMSG;
	return 0;
}

static int read_token(struct json_object *tokens, struct apple_sep_ans_key *key)
{
	struct json_object *found = NULL, *version;

	if (!tokens)
		return -EBADMSG;
	json_object_object_foreach(tokens, name, value) {
		(void)name;
		if (strcmp(text_of(value, "type"), HEADER_TOKEN))
			continue;
		if (found)
			return -EBADMSG;
		found = value;
	}
	version = member(found, "version", json_type_int);
	if (!version)
		return -EBADMSG;
	if (json_object_get_int(version) != TOKEN_VERSION)
		return -EPROTONOSUPPORT;
	return record_decode(text_of(found, "key"), key) ? 0 : -EBADMSG;
}

int header_read(struct crypt_device *cd, struct volume *volume,
		struct apple_sep_ans_key *key)
{
	struct json_object *root;
	const char *text;
	int ret;

	ret = crypt_dump_json(cd, &text, 0);
	if (ret)
		return ret;
	root = json_tokener_parse(text);
	if (!root)
		return -EBADMSG;
	if (has_requirement(root, HEADER_REQ_MIGRATING)) {
		json_object_put(root);
		return -EINPROGRESS;
	}
	ret = read_segment(member(root, "segments", json_type_object), volume);
	if (!ret)
		ret = read_token(member(root, "tokens", json_type_object), key);
	json_object_put(root);
	return ret;
}

static int compute_bounds(struct json_object *root, uint64_t *hdr_size_out,
			  uint64_t *keyslots_end_out)
{
	struct json_object *config = member(root, "config", json_type_object);
	struct json_object *keyslots = member(root, "keyslots", json_type_object);
	uint64_t json_size, hdr_size, max_end;

	if (!config || !number_of(config, "json_size", &json_size))
		return -EBADMSG;
	hdr_size = HDR_BIN_SIZE + json_size;
	max_end = 2 * hdr_size;
	if (keyslots) {
		json_object_object_foreach(keyslots, name, value) {
			struct json_object *area = member(value, "area", json_type_object);
			uint64_t off, sz;

			(void)name;
			if (!area || !number_of(area, "offset", &off) ||
			    !number_of(area, "size", &sz))
				return -EBADMSG;
			if (off > UINT64_MAX - sz)
				return -EBADMSG;
			if (off + sz > max_end)
				max_end = off + sz;
		}
	}
	if (hdr_size_out)
		*hdr_size_out = hdr_size;
	if (keyslots_end_out)
		*keyslots_end_out = max_end;
	return 0;
}

int header_keyslots_bounds(struct crypt_device *cd, uint64_t *hdr_size_out,
			   uint64_t *keyslots_end_out)
{
	struct json_object *root;
	const char *text;
	int ret = crypt_dump_json(cd, &text, 0);

	if (ret)
		return ret;
	root = json_tokener_parse(text);
	if (!root)
		return -EBADMSG;
	ret = compute_bounds(root, hdr_size_out, keyslots_end_out);
	json_object_put(root);
	return ret;
}

int header_read_sw(struct crypt_device *cd, struct sw_volume *vol)
{
	struct json_object *root, *segments, *segment, *sector;
	const char *text, *enc, *uuid;
	int vk_size, ret = -EBADMSG;

	memset(vol, 0, sizeof(*vol));
	ret = crypt_dump_json(cd, &text, 0);
	if (ret)
		return ret;
	root = json_tokener_parse(text);
	if (!root)
		return -EBADMSG;
	if (has_requirement(root, HEADER_REQ_MIGRATING)) {
		ret = -EINPROGRESS;
		goto out;
	}
	segments = member(root, "segments", json_type_object);
	if (!segments) {
		ret = -EBADMSG;
		goto out;
	}
	json_object_object_foreach(segments, name, value) {
		(void)name;
		if (!strcmp(text_of(value, "encryption"), HEADER_CIPHER)) {
			ret = -ENOENT;
			goto out;
		}
	}
	if (json_object_object_length(segments) != 1) {
		ret = -EUCLEAN;
		goto out;
	}
	segment = member(segments, "0", json_type_object);
	sector = member(segment, "sector_size", json_type_int);
	enc = text_of(segment, "encryption");
	if (!segment || !sector ||
	    strcmp(text_of(segment, "type"), "crypt") ||
	    strcmp(enc, HEADER_CIPHER_AT_FIRST) ||
	    json_object_object_get_ex(segment, "integrity", NULL) ||
	    json_object_object_get_ex(segment, "flags", NULL)) {
		ret = -EPROTONOSUPPORT;
		goto out;
	}
	vol->sector_size = (uint32_t)json_object_get_int(sector);
	if (vol->sector_size != 512 && vol->sector_size != 4096) {
		ret = -EPROTONOSUPPORT;
		goto out;
	}
	if (!number_of(segment, "offset", &vol->offset) || !vol->offset ||
	    vol->offset % APPLE_SEP_ANS_SECTOR_SIZE ||
	    !number_of(segment, "iv_tweak", &vol->iv_tweak)) {
		ret = -EBADMSG;
		goto out;
	}
	vol->size = 0;
	if (strcmp(text_of(segment, "size"), "dynamic") &&
	    (!number_of(segment, "size", &vol->size) || !vol->size ||
	     vol->size % APPLE_SEP_ANS_SECTOR_SIZE)) {
		ret = -EBADMSG;
		goto out;
	}
	vk_size = crypt_get_volume_key_size(cd);
	if (vk_size != 32 && vk_size != 64) {
		ret = -EPROTONOSUPPORT;
		goto out;
	}
	vol->key_size = (uint32_t)vk_size;
	snprintf(vol->cipher, sizeof(vol->cipher), "%s", enc);
	uuid = crypt_get_uuid(cd);
	snprintf(vol->uuid, sizeof(vol->uuid), "%s", uuid ? uuid : "");
	ret = compute_bounds(root, &vol->hdr_size, &vol->keyslots_end);
out:
	json_object_put(root);
	return ret;
}
