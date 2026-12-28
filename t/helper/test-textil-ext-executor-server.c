#define USE_THE_REPOSITORY_VARIABLE

/*
 * test-textil-ext-executor-server.c: mock IPC server for executor tests.
 *
 * Subcommands:
 *   SUPPORTS_SIMPLE_IPC   - exits 0 if simple-ipc is available
 *   run-daemon            - run synchronous IPC server (foreground)
 *   start-daemon          - start IPC server in background
 *   stop-daemon           - send quit to running server
 *   is-active             - probe server liveness
 *
 * Options:
 *   --name=<path>         - socket/pipe path (default: "textil-executor-test")
 *   --reply-mode=<mode>   - ok, rejected, error, invalid-pkt, echo, ...
 *   --threads=<n>         - server threads (default: 1)
 */

#include "test-tool.h"
#include "textil-ext-executor.h"
#include "gettext.h"
#include "strbuf.h"
#include "parse-options.h"
#include "alloc.h"
#include "string-list.h"
#include "write-or-die.h"
#include "repository.h"
#include "setup.h"
#include "diff.h"
#include "diffcore.h"
#include "read-cache-ll.h"
#include "textil-ext-policy.h"
#include "hex.h"
#include "tempfile.h"

#ifndef SUPPORTS_SIMPLE_IPC
int cmd__textil_ext_executor_server(int argc, const char **argv)
{
	die("simple IPC not available on this platform");
}
#else

#include "simple-ipc.h"
#include "strvec.h"
#include "run-command.h"
#include "pkt-line.h"

enum reply_mode {
	REPLY_OK,
	REPLY_REJECTED,
	REPLY_ERROR,
	REPLY_REJECTED_CONNECT_MESSAGE,
	REPLY_ERROR_ENDPOINT_MESSAGE,
	REPLY_INVALID_PKT,
	REPLY_ECHO,
	REPLY_VALIDATE_REQUEST,
	REPLY_TRAILING_AFTER_FLUSH,
	REPLY_INVALID_STATUS,
	REPLY_MISSING_STATUS,
	REPLY_NO_FLUSH,
	REPLY_MISSING_MESSAGE,
	REPLY_REORDERED,
	REPLY_CONTROL_CHAR,
	REPLY_UNKNOWN_KEY,
	REPLY_LARGE_INVALID_PKT,
	REPLY_MESSAGE_MAX,
	REPLY_MESSAGE_TOO_LONG,
	REPLY_DUPLICATE_KEY,
	REPLY_MATERIALIZE_OK,
	REPLY_MATERIALIZE_REJECTED,
	REPLY_MATERIALIZE_SRC_PATH_RELATIVE,
	REPLY_MATERIALIZE_SOURCE_OVERFLOW,
	REPLY_MATERIALIZE_SRC_PATH_MAX,
	REPLY_MATERIALIZE_SRC_PATH_TOO_LONG,
	REPLY_MATERIALIZE_SRC_PATH_WITH_STATUS_ERROR,
	REPLY_MATERIALIZE_OK_WITHOUT_SRC_PATH,
	REPLY_MATERIALIZE_OK_WITH_MESSAGE,
	REPLY_MATERIALIZE_SRC_PATH_WINDOWS_VERBATIM,
	REPLY_MATERIALIZE_SRC_PATH_WINDOWS_UNC,
	REPLY_MATERIALIZE_CHECKOUT,
	REPLY_MATERIALIZE_CHECKOUT_SHORT_SOURCE,
	REPLY_MATERIALIZE_COUNT_MISMATCH,
	REPLY_VALIDATE_REQUEST_MATERIALIZE,
	REPLY_CHECKIN_CONVERT_CHECKIN,
	REPLY_VALIDATE_REQUEST_CHECKIN_CONVERT,
	REPLY_CHECKIN_CONVERT_BAD_POINTER,
	REPLY_CHECKIN_CONVERT_NON_HEX_POINTER,
	REPLY_BATCH_CHECKOUT,
	REPLY_ORDERED_BATCH_CHECKOUT,
	REPLY_LATER_PREFLIGHT_ERROR,
	REPLY_LATER_MATERIALIZE_ERROR,
	REPLY_ADMITTED_CHECKOUT, /* single-path lazy-admission regression */
	REPLY_PLACEHOLDER_CHECKOUT, /* placeholder preflight and checkout_file */
	REPLY_CHECKIN_DEFERRED, /* fence_oid for deferred checkins, logged fences */
	REPLY_CHECKIN_DEFERRED_FENCE_ERROR,
	REPLY_CHECKIN_CONTENT, /* Return exact input bytes, including empty input. */
};

static struct {
	const char *path;
	enum reply_mode mode;
	int nr_threads;
	int max_wait_sec;
	const char *trace_log_path;
} server_args = {
	.path = "textil-executor-test",
	.mode = REPLY_OK,
	.nr_threads = 1,
	.max_wait_sec = 30,
	.trace_log_path = NULL,
};

static int trace_request_seq;
static int preflight_request_nr;
static int materialize_request_nr;
static int checkout_items;

/* send-preflight のオプション値。トップレベルで解析する。 */
static struct {
	const char *path;
	int path_inject_lf;
	const char *rule_id;
	const char *attr_filter;
	const char *blob_oid;
	const char *operation;
	const char *repo_root;
	int strict;
	int regular_file;
} preflight_args = {
	.path = NULL,
	.path_inject_lf = 0,
	.rule_id = "lfs-takeover",
	.attr_filter = "lfs",
	.blob_oid = "aabbccdd00112233445566778899aabbccddeeff",
	.operation = "checkout",
	.repo_root = "/tmp/fake-repo",
	.strict = 1,
	.regular_file = 1,
};

static enum reply_mode parse_reply_mode(const char *s)
{
	if (!strcmp(s, "ok"))
		return REPLY_OK;
	if (!strcmp(s, "rejected"))
		return REPLY_REJECTED;
	if (!strcmp(s, "error"))
		return REPLY_ERROR;
	if (!strcmp(s, "rejected-connect-message"))
		return REPLY_REJECTED_CONNECT_MESSAGE;
	if (!strcmp(s, "error-endpoint-message"))
		return REPLY_ERROR_ENDPOINT_MESSAGE;
	if (!strcmp(s, "invalid-pkt"))
		return REPLY_INVALID_PKT;
	if (!strcmp(s, "echo"))
		return REPLY_ECHO;
	if (!strcmp(s, "validate-request"))
		return REPLY_VALIDATE_REQUEST;
	if (!strcmp(s, "trailing-after-flush"))
		return REPLY_TRAILING_AFTER_FLUSH;
	if (!strcmp(s, "invalid-status"))
		return REPLY_INVALID_STATUS;
	if (!strcmp(s, "missing-status"))
		return REPLY_MISSING_STATUS;
	if (!strcmp(s, "no-flush"))
		return REPLY_NO_FLUSH;
	if (!strcmp(s, "missing-message"))
		return REPLY_MISSING_MESSAGE;
	if (!strcmp(s, "reordered"))
		return REPLY_REORDERED;
	if (!strcmp(s, "control-char"))
		return REPLY_CONTROL_CHAR;
	if (!strcmp(s, "unknown-key"))
		return REPLY_UNKNOWN_KEY;
	if (!strcmp(s, "large-invalid-pkt"))
		return REPLY_LARGE_INVALID_PKT;
	if (!strcmp(s, "message-max"))
		return REPLY_MESSAGE_MAX;
	if (!strcmp(s, "message-too-long"))
		return REPLY_MESSAGE_TOO_LONG;
	if (!strcmp(s, "duplicate-key"))
		return REPLY_DUPLICATE_KEY;
	if (!strcmp(s, "materialize-ok"))
		return REPLY_MATERIALIZE_OK;
	if (!strcmp(s, "materialize-rejected"))
		return REPLY_MATERIALIZE_REJECTED;
	if (!strcmp(s, "materialize-src-path-relative"))
		return REPLY_MATERIALIZE_SRC_PATH_RELATIVE;
	if (!strcmp(s, "materialize-source-overflow"))
		return REPLY_MATERIALIZE_SOURCE_OVERFLOW;
	if (!strcmp(s, "materialize-src-path-with-status-error"))
		return REPLY_MATERIALIZE_SRC_PATH_WITH_STATUS_ERROR;
	if (!strcmp(s, "materialize-ok-without-src-path"))
		return REPLY_MATERIALIZE_OK_WITHOUT_SRC_PATH;
	if (!strcmp(s, "materialize-ok-with-message"))
		return REPLY_MATERIALIZE_OK_WITH_MESSAGE;
	if (!strcmp(s, "materialize-src-path-max"))
		return REPLY_MATERIALIZE_SRC_PATH_MAX;
	if (!strcmp(s, "materialize-src-path-too-long"))
		return REPLY_MATERIALIZE_SRC_PATH_TOO_LONG;
	if (!strcmp(s, "materialize-src-path-windows-verbatim"))
		return REPLY_MATERIALIZE_SRC_PATH_WINDOWS_VERBATIM;
	if (!strcmp(s, "materialize-src-path-windows-unc"))
		return REPLY_MATERIALIZE_SRC_PATH_WINDOWS_UNC;
	if (!strcmp(s, "materialize-checkout"))
		return REPLY_MATERIALIZE_CHECKOUT;
	if (!strcmp(s, "materialize-checkout-short-source"))
		return REPLY_MATERIALIZE_CHECKOUT_SHORT_SOURCE;
	if (!strcmp(s, "batch-checkout"))
		return REPLY_BATCH_CHECKOUT;
	if (!strcmp(s, "ordered-batch-checkout"))
		return REPLY_ORDERED_BATCH_CHECKOUT;
	if (!strcmp(s, "later-preflight-error"))
		return REPLY_LATER_PREFLIGHT_ERROR;
	if (!strcmp(s, "later-materialize-error"))
		return REPLY_LATER_MATERIALIZE_ERROR;
	if (!strcmp(s, "admitted-checkout"))
		return REPLY_ADMITTED_CHECKOUT;
	if (!strcmp(s, "placeholder-checkout"))
		return REPLY_PLACEHOLDER_CHECKOUT;
	if (!strcmp(s, "materialize-count-mismatch"))
		return REPLY_MATERIALIZE_COUNT_MISMATCH;
	if (!strcmp(s, "validate-request-materialize"))
		return REPLY_VALIDATE_REQUEST_MATERIALIZE;
	if (!strcmp(s, "checkin-convert-checkin"))
		return REPLY_CHECKIN_CONVERT_CHECKIN;
	if (!strcmp(s, "checkin-convert-bad-pointer"))
		return REPLY_CHECKIN_CONVERT_BAD_POINTER;
	if (!strcmp(s, "checkin-convert-non-hex-pointer"))
		return REPLY_CHECKIN_CONVERT_NON_HEX_POINTER;
	if (!strcmp(s, "validate-request-checkin-convert"))
		return REPLY_VALIDATE_REQUEST_CHECKIN_CONVERT;
	if (!strcmp(s, "checkin-deferred"))
		return REPLY_CHECKIN_DEFERRED;
	if (!strcmp(s, "checkin-deferred-fence-error"))
		return REPLY_CHECKIN_DEFERRED_FENCE_ERROR;
	if (!strcmp(s, "checkin-content"))
		return REPLY_CHECKIN_CONTENT;
	die("unknown reply-mode: '%s'", s);
}

/*
 * Max request size accepted by the validator.
 * Prevents allocation bombs in the test helper.
 * 1 MiB is generous for any realistic preflight batch.
 */
#define MAX_VALIDATE_REQUEST_SIZE TEXTIL_EXT_MAX_REQUEST_BYTES

/* --- In-memory pkt-line reader (same as executor, local copy) ----------- */

enum pktline_mem_status {
	PKTLINE_MEM_DATA,
	PKTLINE_MEM_FLUSH,
	PKTLINE_MEM_DELIM,
	PKTLINE_MEM_ERROR,
};

static int hexval_safe(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static enum pktline_mem_status pktline_read_mem(
	const char *buf, size_t total, size_t *pos,
	const char **out_line, size_t *out_len)
{
	int pkt_len = 0;
	size_t data_len;
	int i;

	if (*pos + 4 > total)
		return PKTLINE_MEM_ERROR;

	for (i = 0; i < 4; i++) {
		int v = hexval_safe((unsigned char)buf[*pos + i]);
		if (v < 0)
			return PKTLINE_MEM_ERROR;
		pkt_len = (pkt_len << 4) | v;
	}

	if (pkt_len == 0) {
		*pos += 4;
		return PKTLINE_MEM_FLUSH;
	}
	if (pkt_len == 1) {
		*pos += 4;
		return PKTLINE_MEM_DELIM;
	}
	if (pkt_len < 4)
		return PKTLINE_MEM_ERROR;

	data_len = (size_t)(pkt_len - 4);
	if (*pos + 4 + data_len > total)
		return PKTLINE_MEM_ERROR;

	*out_line = buf + *pos + 4;
	*out_len = data_len;
	*pos += 4 + data_len;

	/* Chomp trailing LF */
	if (*out_len > 0 && (*out_line)[*out_len - 1] == '\n')
		(*out_len)--;

	return PKTLINE_MEM_DATA;
}

/* --- Helper: write raw bytes as a pkt-line ------------------------------ */

static void pkt_buf_add_raw(struct strbuf *buf, const char *data, size_t len)
{
	char hdr[4];
	set_packet_header(hdr, (int)(4 + len));
	strbuf_add(buf, hdr, 4);
	strbuf_add(buf, data, len);
}

/* --- Helper: parse key=value from a data line --------------------------- */

static int parse_kv(const char *line, size_t line_len,
		    const char **key_out, size_t *key_len_out,
		    const char **val_out, size_t *val_len_out)
{
	const char *eq = memchr(line, '=', line_len);
	if (!eq)
		return -1;
	*key_out = line;
	*key_len_out = (size_t)(eq - line);
	*val_out = eq + 1;
	*val_len_out = line_len - *key_len_out - 1;
	return 0;
}

static int kv_matches(const char *key, size_t key_len,
		      const char *expected)
{
	return key_len == strlen(expected) &&
	       !memcmp(key, expected, key_len);
}

static int val_equals(const char *val, size_t val_len,
		      const char *expected)
{
	return val_len == strlen(expected) &&
	       !memcmp(val, expected, val_len);
}

static int parse_checkout_admission(const char *val, size_t val_len,
				    enum textil_ext_checkout_admission *admission)
{
	if (val_equals(val, val_len, "materialize"))
		*admission = TEXTIL_EXT_CHECKOUT_MATERIALIZE;
	else if (val_equals(val, val_len, "verified_two_tree"))
		*admission = TEXTIL_EXT_CHECKOUT_VERIFIED_TWO_TREE;
	else if (val_equals(val, val_len, "verified_initial_absence"))
		*admission = TEXTIL_EXT_CHECKOUT_VERIFIED_INITIAL_ABSENCE;
	else
		return -1;
	return 0;
}

/*
 * Structural pkt-line v1 validation of a batch request.
 *
 * Validates:
 *   Header section (before first delim):
 *   - "version": must be "1"
 *   - "command": must be "preflight_batch" or "materialize_batch"
 *   - "phase": must be "preflight" or "materialize"
 *   - "operation": non-empty string
 *   - "repo_root": optional string
 *
 *   Item sections (between delims, terminated by flush):
 *   - "path": required, non-empty
 *   - "rule_id": required, non-empty
 *   - other item fields accepted
 *
 *   At least one item is required.
 *
 * Returns 1 if valid, 0 if not.
 * On failure, writes a short reason to 'reason'.
 */
static int validate_batch_request(const char *req, size_t req_len,
				  struct strbuf *reason)
{
	size_t pos = 0;
	int has_version = 0, has_command = 0, has_phase = 0;
	int has_operation = 0;
	int nr_items = 0;
	int in_header = 1;
	int has_path = 0, has_rule_id = 0;
	int has_checkout_admission = 0;
	int command_is_preflight = 0, phase_is_preflight = 0;
	int command_is_checkin_convert = 0, phase_is_checkin_convert = 0;

	if (req_len > MAX_VALIDATE_REQUEST_SIZE) {
		strbuf_addstr(reason, "request too large");
		return 0;
	}

	for (;;) {
		const char *line;
		size_t line_len;
		enum pktline_mem_status st;
		const char *key, *val;
		size_t key_len, val_len;

		st = pktline_read_mem(req, req_len, &pos, &line, &line_len);

		if (st == PKTLINE_MEM_ERROR) {
			strbuf_addstr(reason, "malformed pkt-line");
			return 0;
		}

		if (st == PKTLINE_MEM_FLUSH) {
			/* Validate last item if we were in item mode */
			if (!in_header) {
				if (!has_path) {
					strbuf_addstr(reason,
						      "item missing path");
					return 0;
				}
				if (!has_rule_id) {
					strbuf_addstr(reason,
						      "item missing rule_id");
					return 0;
				}
				if (phase_is_preflight && !has_checkout_admission) {
					strbuf_addstr(reason, "item missing checkout_admission");
					return 0;
				}
			}
			break;
		}

		if (st == PKTLINE_MEM_DELIM) {
			if (in_header) {
				/* Validate header completeness */
				if (!has_version) {
					strbuf_addstr(reason,
						      "missing version");
					return 0;
				}
				if (!has_command) {
					strbuf_addstr(reason,
						      "missing command");
					return 0;
				}
				if (!has_phase) {
					strbuf_addstr(reason,
						      "missing phase");
					return 0;
				}
				if (!has_operation) {
					strbuf_addstr(reason,
						      "missing operation");
					return 0;
				}
				/* Verify command-phase pairing */
				if (command_is_preflight != phase_is_preflight ||
				    command_is_checkin_convert != phase_is_checkin_convert) {
					strbuf_addstr(reason,
						      "command-phase mismatch");
					return 0;
				}
				in_header = 0;
			} else {
				/* Validate previous item */
				if (!has_path) {
					strbuf_addstr(reason,
						      "item missing path");
					return 0;
				}
				if (!has_rule_id) {
					strbuf_addstr(reason,
						      "item missing rule_id");
					return 0;
				}
				if (phase_is_preflight && !has_checkout_admission) {
					strbuf_addstr(reason, "item missing checkout_admission");
					return 0;
				}
			}
			nr_items++;
			has_path = 0;
			has_rule_id = 0;
			has_checkout_admission = 0;
			continue;
		}

		/* PKTLINE_MEM_DATA */
		if (parse_kv(line, line_len, &key, &key_len,
			     &val, &val_len)) {
			strbuf_addstr(reason, "malformed key=value");
			return 0;
		}

		if (in_header) {
			if (kv_matches(key, key_len, "version")) {
				if (!val_equals(val, val_len, "1")) {
					strbuf_addstr(reason,
						      "version must be 1");
					return 0;
				}
				has_version = 1;
			} else if (kv_matches(key, key_len, "command")) {
				if (!val_equals(val, val_len,
						"preflight_batch") &&
				    !val_equals(val, val_len,
						"materialize_batch") &&
				    !val_equals(val, val_len,
						"checkout_file") &&
				    !val_equals(val, val_len,
						"checkin_convert_batch")) {
					strbuf_addstr(reason,
						      "command must be "
						      "preflight_batch, "
						      "materialize_batch, or "
						      "checkin_convert_batch");
					return 0;
				}
				command_is_preflight = val_equals(
					val, val_len, "preflight_batch");
				command_is_checkin_convert = val_equals(
					val, val_len, "checkin_convert_batch");
				has_command = 1;
			} else if (kv_matches(key, key_len, "phase")) {
				if (!val_equals(val, val_len, "preflight") &&
				    !val_equals(val, val_len, "materialize") &&
				    !val_equals(val, val_len, "checkin_convert")) {
					strbuf_addstr(reason,
						      "phase must be "
						      "preflight, "
						      "materialize, or "
						      "checkin_convert");
					return 0;
				}
				phase_is_preflight = val_equals(
					val, val_len, "preflight");
				phase_is_checkin_convert = val_equals(
					val, val_len, "checkin_convert");
				has_phase = 1;
			} else if (kv_matches(key, key_len, "operation")) {
				if (!val_len) {
					strbuf_addstr(reason,
						      "operation must be "
						      "non-empty");
					return 0;
				}
				has_operation = 1;
			} else if (kv_matches(key, key_len, "repo_root")) {
				/* optional, accept any value */
			} else {
				/* accept unknown header keys */
			}
		} else {
			/* Item fields */
			if (kv_matches(key, key_len, "path")) {
				if (!val_len) {
					strbuf_addstr(reason,
						      "path must be "
						      "non-empty");
					return 0;
				}
				has_path = 1;
			} else if (kv_matches(key, key_len, "rule_id")) {
				if (!val_len) {
					strbuf_addstr(reason,
						      "rule_id must be "
						      "non-empty");
					return 0;
				}
				has_rule_id = 1;
			} else if (kv_matches(key, key_len, "blob_oid")) {
				if (!val_len) {
					strbuf_addstr(reason,
						      "blob_oid must be "
						      "non-empty");
					return 0;
				}
			} else if (kv_matches(key, key_len, "input_path")) {
				if (!val_len) {
					strbuf_addstr(reason,
						      "input_path must be "
						      "non-empty");
					return 0;
				}
			} else if (kv_matches(key, key_len, "checkout_admission")) {
				enum textil_ext_checkout_admission admission;

				if (!phase_is_preflight || has_checkout_admission ||
				    parse_checkout_admission(val, val_len, &admission)) {
					strbuf_addstr(reason, "invalid checkout_admission");
					return 0;
				}
				has_checkout_admission = 1;
			} else if (kv_matches(key, key_len, "checkout_two_tree") ||
				   kv_matches(key, key_len, "checkout_verified") ||
				   kv_matches(key, key_len, "checkout_overwrite")) {
				strbuf_addstr(reason, "legacy checkout admission");
				return 0;
			}
			/* Accept other item fields without validation */
		}
	}

	if (nr_items == 0) {
		strbuf_addstr(reason, "no items");
		return 0;
	}

	if (!has_version) {
		strbuf_addstr(reason, "missing version");
		return 0;
	}

	return 1;
}

/* --- Build pkt-line reply helpers --------------------------------------- */

static void build_ok_reply(struct strbuf *out,
			   const char *request, size_t request_len)
{
	size_t pos = 0;
	packet_buf_write(out, "status=ok\n");
	for (;;) {
		const char *line;
		size_t line_len;
		enum pktline_mem_status status =
			pktline_read_mem(request, request_len, &pos, &line, &line_len);
		if (status == PKTLINE_MEM_FLUSH || status == PKTLINE_MEM_ERROR)
			break;
		if (status == PKTLINE_MEM_DELIM) {
			packet_buf_delim(out);
			packet_buf_write(out, "disposition=materialize\n");
		}
	}
	packet_buf_flush(out);
}

static void build_rejected_reply(struct strbuf *out, const char *message)
{
	packet_buf_write(out, "status=rejected\n");
	packet_buf_write(out, "message=%s\n", message);
	packet_buf_flush(out);
}

static void build_error_reply(struct strbuf *out, const char *message)
{
	packet_buf_write(out, "status=error\n");
	packet_buf_write(out, "message=%s\n", message);
	packet_buf_flush(out);
}

/*
 * Deferred-durability controller double. A checkin reply carries one
 * pointer src_path per item and, when the request is deferred, a
 * fence_oid derived from the item path. Every request is appended to the
 * trace log as "<command> deferred=<0|1> items=<n>", with " content=hash"
 * when it asks for the pointer alone.
 */
static const char checkin_pointer[] =
	"version https://git-lfs.github.com/spec/v1\n"
	"oid sha256:0000000000000000000000000000000000000000000000000000000000000000\n"
	"size 42\n";

static void packet_buf_write_hex_pointer(struct strbuf *reply, const char *text)
{
	static const char hex[] = "0123456789abcdef";
	struct strbuf line = STRBUF_INIT;
	const unsigned char *p;

	strbuf_grow(&line, 9 + 2 * strlen(text));
	strbuf_addstr(&line, "pointer=");
	for (p = (const unsigned char *)text; *p; p++) {
		strbuf_addch(&line, hex[*p >> 4]);
		strbuf_addch(&line, hex[*p & 15]);
	}
	strbuf_addch(&line, '\n');
	packet_buf_write(reply, "%s", line.buf);
	strbuf_release(&line);
}

static int reply_checkin_deferred(const char *request, size_t request_len,
				  struct strbuf *reply, int fence_fails)
{
	size_t pos = 0;
	int in_header = 1, deferred = 0, fence = 0, hash = 0, nr_items = 0;
	struct string_list paths = STRING_LIST_INIT_DUP;
	size_t i;

	for (;;) {
		const char *line, *key, *val;
		size_t line_len, key_len, val_len;
		enum pktline_mem_status st = pktline_read_mem(request, request_len,
							      &pos, &line, &line_len);
		if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
			break;
		if (st == PKTLINE_MEM_DELIM) {
			in_header = 0;
			nr_items++;
			continue;
		}
		if (parse_kv(line, line_len, &key, &key_len, &val, &val_len))
			continue;
		if (in_header) {
			if (kv_matches(key, key_len, "durability") &&
			    val_equals(val, val_len, "deferred"))
				deferred = 1;
			else if (kv_matches(key, key_len, "content") &&
				 val_equals(val, val_len, "hash"))
				hash = 1;
			else if (kv_matches(key, key_len, "command") &&
				 val_equals(val, val_len, "durability_fence"))
				fence = 1;
		} else if (kv_matches(key, key_len, "path")) {
			string_list_append_nodup(&paths, xmemdupz(val, val_len));
		}
	}

	if (server_args.trace_log_path) {
		FILE *fp = fopen(server_args.trace_log_path, "a");
		if (fp) {
			fprintf(fp, "%s deferred=%d items=%d%s\n",
				fence ? "fence" : "checkin", deferred, nr_items,
				hash ? " content=hash" : "");
			fclose(fp);
		}
	}

	if (fence) {
		if (fence_fails)
			build_error_reply(reply, "mock fence failure");
		else {
			packet_buf_write(reply, "status=ok\n");
			packet_buf_flush(reply);
		}
		string_list_clear(&paths, 0);
		return 0;
	}

	packet_buf_write(reply, "status=ok\n");
	for (i = 0; i < paths.nr; i++) {
		struct strbuf pointer = STRBUF_INIT;
		uint32_t h = 2166136261u;
		const char *p;

		for (p = paths.items[i].string; *p; p++)
			h = (h ^ (unsigned char)*p) * 16777619u;
		strbuf_addf(&pointer,
			    "version https://git-lfs.github.com/spec/v1\n"
			    "oid sha256:%064x\nsize 42\n", h);
		packet_buf_delim(reply);
		packet_buf_write_hex_pointer(reply, pointer.buf);
		if (deferred)
			packet_buf_write(reply, "fence_oid=%064x\n", h);
		strbuf_release(&pointer);
	}
	packet_buf_flush(reply);
	string_list_clear(&paths, 0);
	return 0;
}

static int is_checkout_file_request(const char *request, size_t request_len)
{
	size_t pos = 0;
	for (;;) {
		const char *line;
		size_t len;
		enum pktline_mem_status status =
			pktline_read_mem(request, request_len, &pos, &line, &len);
		if (status != PKTLINE_MEM_DATA)
			return 0;
		if (len == strlen("command=checkout_file") &&
		    !memcmp(line, "command=checkout_file", len))
			return 1;
	}
}

/* checkout_file must say whether its output's stat reaches the index. */
static int has_output_index(const char *request, size_t request_len)
{
	size_t pos = 0;
	for (;;) {
		const char *line;
		size_t len;
		enum pktline_mem_status status =
			pktline_read_mem(request, request_len, &pos, &line, &len);
		if (status != PKTLINE_MEM_DATA)
			return 0;
		if ((len == strlen("output_index=recorded") &&
		     !memcmp(line, "output_index=recorded", len)) ||
		    (len == strlen("output_index=unrecorded") &&
		     !memcmp(line, "output_index=unrecorded", len)))
			return 1;
	}
}

/* One disposition=placeholder per request item: the native-scope outcome. */
static void build_placeholder_reply(struct strbuf *out,
				    const char *request, size_t request_len)
{
	size_t pos = 0;
	packet_buf_write(out, "status=ok\n");
	for (;;) {
		const char *line;
		size_t line_len;
		enum pktline_mem_status status =
			pktline_read_mem(request, request_len, &pos, &line, &line_len);
		if (status == PKTLINE_MEM_FLUSH || status == PKTLINE_MEM_ERROR)
			break;
		if (status == PKTLINE_MEM_DELIM) {
			packet_buf_delim(out);
			packet_buf_write(out, "disposition=placeholder\n");
		}
	}
	packet_buf_flush(out);
}

static int app_cb(void *application_data UNUSED,
		  const char *request, size_t request_len,
		  ipc_server_reply_cb *reply_cb,
		  struct ipc_server_reply_data *reply_data)
{
	struct strbuf reply = STRBUF_INIT;
	int ret;

	if (request_len == 4 && !strncmp(request, "quit", 4))
		return SIMPLE_IPC_QUIT;
	/* These byte-output oracle servers register no native placeholder scope.
	 * The real Rust controller's same typed outcome is MaterializeBytes.
	 * placeholder-checkout stands in for a registered scope: the output
	 * stays the empty native file Git created. */
	if (is_checkout_file_request(request, request_len)) {
		struct strbuf reason = STRBUF_INIT;
		if (!validate_batch_request(request, request_len, &reason))
			build_error_reply(&reply, reason.buf);
		else if (!has_output_index(request, request_len))
			build_error_reply(&reply, "checkout_file missing output_index");
		else if (server_args.mode == REPLY_PLACEHOLDER_CHECKOUT)
			build_placeholder_reply(&reply, request, request_len);
		else
			build_ok_reply(&reply, request, request_len);
		strbuf_release(&reason);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	switch (server_args.mode) {
	case REPLY_CHECKIN_DEFERRED:
	case REPLY_CHECKIN_DEFERRED_FENCE_ERROR:
		reply_checkin_deferred(request, request_len, &reply,
				       server_args.mode == REPLY_CHECKIN_DEFERRED_FENCE_ERROR);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_OK:
		build_ok_reply(&reply, request, request_len);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_PLACEHOLDER_CHECKOUT:
		build_placeholder_reply(&reply, request, request_len);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_REJECTED:
	case REPLY_REJECTED_CONNECT_MESSAGE:
		build_rejected_reply(&reply,
			server_args.mode == REPLY_REJECTED_CONNECT_MESSAGE ?
			"failed to connect to endpoint (controller rejection)" : "mock rejection");
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_ERROR:
	case REPLY_ERROR_ENDPOINT_MESSAGE:
		build_error_reply(&reply,
			server_args.mode == REPLY_ERROR_ENDPOINT_MESSAGE ?
			"TEXTIL_GIT_EXT_ENDPOINT is not set (controller error)" : "mock error");
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_INVALID_PKT:
		return reply_cb(reply_data,
				"this is not pkt-line at all",
				strlen("this is not pkt-line at all"));

	case REPLY_ECHO:
		return reply_cb(reply_data, request, request_len);

	case REPLY_VALIDATE_REQUEST: {
		struct strbuf reason = STRBUF_INIT;

		if (validate_batch_request(request, request_len,
					   &reason)) {
			build_ok_reply(&reply, request, request_len);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		} else {
			build_error_reply(&reply, reason.buf);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		}
		strbuf_release(&reason);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_TRAILING_AFTER_FLUSH:
		/* Valid ok reply + extra data after flush */
		build_ok_reply(&reply, request, request_len);
		strbuf_addstr(&reply, "GARBAGE");
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_INVALID_STATUS:
		/* status value not ok|rejected|error */
		packet_buf_write(&reply, "status=maybe\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MISSING_STATUS:
		/* No status line, just message + flush */
		packet_buf_write(&reply, "message=no status here\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_NO_FLUSH:
		/* status=ok pkt-line but no flush terminator */
		packet_buf_write(&reply, "status=ok\n");
		/* deliberately omit flush */
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MISSING_MESSAGE:
		/* status=rejected but no message line */
		packet_buf_write(&reply, "status=rejected\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_REORDERED:
		/* message before status (key-order independence test) */
		packet_buf_write(&reply, "message=reordered rejection\n");
		packet_buf_write(&reply, "status=rejected\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_CONTROL_CHAR: {
		/* status=error with control char (0x01) in message value */
		struct strbuf line = STRBUF_INIT;
		packet_buf_write(&reply, "status=error\n");
		strbuf_addstr(&line, "message=bad");
		strbuf_addch(&line, 0x01);
		strbuf_addstr(&line, "char\n");
		pkt_buf_add_raw(&reply, line.buf, line.len);
		strbuf_release(&line);
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_UNKNOWN_KEY:
		/* status=ok + unknown key "extra" */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_write(&reply, "extra=nope\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_LARGE_INVALID_PKT: {
		/* Size alone is legal; malformed inner framing is still rejected. */
		strbuf_addchars(&reply, 'A', 65537);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_MESSAGE_MAX:
	case REPLY_MESSAGE_TOO_LONG: {
		struct strbuf message = STRBUF_INIT;
		strbuf_addchars(&message, 'x',
			       server_args.mode == REPLY_MESSAGE_MAX ? 4096 : 4097);
		build_error_reply(&reply, message.buf);
		strbuf_release(&message);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_MATERIALIZE_SRC_PATH_MAX:
	case REPLY_MATERIALIZE_SRC_PATH_TOO_LONG: {
		struct strbuf path = STRBUF_INIT;
		strbuf_addch(&path, '/');
		strbuf_addchars(&path, 'a',
			       server_args.mode == REPLY_MATERIALIZE_SRC_PATH_MAX ?
			       4095 : 4096);
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=0:0:%s\n", path.buf);
		packet_buf_flush(&reply);
		strbuf_release(&path);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_DUPLICATE_KEY:
		/* status appears twice */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_write(&reply, "status=rejected\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_OK:
		/* materialize ok with 1 src_path (matches 1-item batch) */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=0:0:/tmp/textil/materialize/aa/bb/aabb1234\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_REJECTED:
		/* materialize rejected with message, no src_path */
		packet_buf_write(&reply, "status=rejected\n");
		packet_buf_write(&reply, "message=2 object(s) not available for materialize\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_SRC_PATH_RELATIVE:
		/* materialize ok but src_path is relative (invalid) */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=0:0:relative/path/file.bin\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_SOURCE_OVERFLOW:
		/* offset + length exceeds INT64_MAX (offset alone overflows it) */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=18446744073709551615:1:/x\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_SRC_PATH_WITH_STATUS_ERROR:
		/* status=error but includes src_path (forbidden) */
		packet_buf_write(&reply, "status=error\n");
		packet_buf_write(&reply, "message=something failed\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=0:0:/tmp/should/not/be/here\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_OK_WITHOUT_SRC_PATH:
		/* materialize status=ok but no delim/src_path (contract violation) */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_OK_WITH_MESSAGE:
		/* materialize status=ok with message (forbidden for materialize ok) */
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_write(&reply, "message=should not be here\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "source=0:0:/tmp/textil/materialize/aa/bb/aabb1234\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_SRC_PATH_WINDOWS_VERBATIM:
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply,
				 "source=0:0:\\\\?\\C:\\textil\\materialize\\aa\\bb\\aabb1234.bin\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_SRC_PATH_WINDOWS_UNC:
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply,
				 "source=0:0:\\\\server\\share\\textil\\materialize\\aa\\bb\\aabb1234.bin\n");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_MATERIALIZE_CHECKOUT:
	case REPLY_MATERIALIZE_CHECKOUT_SHORT_SOURCE: {
		/*
		 * Parse request to extract item paths, create temp files
		 * with predictable content, return source ranges. The
		 * short-source mode claims one byte past the end of each file.
		 */
		size_t pos = 0;
		int in_header = 1;
		int nr_items = 0;
		struct strbuf *item_paths = NULL;
		int alloc_items = 0;
		struct strbuf cur_path = STRBUF_INIT;
		int i;

		/* Parse request to count items and extract paths */
		for (;;) {
			const char *line;
			size_t line_len;
			enum pktline_mem_status st;
			const char *key, *val;
			size_t key_len, val_len;

			st = pktline_read_mem(request, request_len,
					      &pos, &line, &line_len);
			if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
				break;
			if (st == PKTLINE_MEM_DELIM) {
				if (!in_header && cur_path.len) {
					/* save previous item path */
					ALLOC_GROW(item_paths, nr_items + 1,
						   alloc_items);
					strbuf_init(&item_paths[nr_items], 0);
					strbuf_addbuf(&item_paths[nr_items],
						      &cur_path);
					nr_items++;
				}
				in_header = 0;
				strbuf_reset(&cur_path);
				continue;
			}
			if (st != PKTLINE_MEM_DATA)
				continue;
			if (in_header) {
				if (!parse_kv(line, line_len, &key, &key_len,
					      &val, &val_len) &&
				    kv_matches(key, key_len, "phase") &&
				    val_equals(val, val_len, "preflight")) {
					build_ok_reply(&reply, request, request_len);
					ret = reply_cb(reply_data, reply.buf, reply.len);
					strbuf_release(&reply);
					strbuf_release(&cur_path);
					return ret;
				}
				continue;
			}
			if (!parse_kv(line, line_len, &key, &key_len,
				      &val, &val_len) &&
			    kv_matches(key, key_len, "path"))
				strbuf_add(&cur_path, val, val_len);
		}
		/* Save last item if any */
		if (!in_header && cur_path.len) {
			ALLOC_GROW(item_paths, nr_items + 1, alloc_items);
			strbuf_init(&item_paths[nr_items], 0);
			strbuf_addbuf(&item_paths[nr_items], &cur_path);
			nr_items++;
		}
		strbuf_release(&cur_path);

		if (!nr_items) {
			build_error_reply(&reply,
					  "no items in materialize request");
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			free(item_paths);
			return ret;
		}

		/* Build reply: status=ok + src_paths */
		packet_buf_write(&reply, "status=ok\n");
		for (i = 0; i < nr_items; i++) {
			struct strbuf tmp_path = STRBUF_INIT;
			int tmp_fd;

			strbuf_addf(&tmp_path, "%s/materialize-XXXXXX",
				    getenv("TMPDIR") ? getenv("TMPDIR")
						     : "/tmp");
			tmp_fd = mkstemp(tmp_path.buf);
			if (tmp_fd >= 0) {
				const char *content = "materialized-by-textil\n";
				write_in_full(tmp_fd, content, strlen(content));
				close(tmp_fd);
			}
			packet_buf_delim(&reply);
			packet_buf_write(&reply, "source=0:%d:%s\n",
					 (int)strlen("materialized-by-textil\n") +
					 (server_args.mode == REPLY_MATERIALIZE_CHECKOUT_SHORT_SOURCE),
					 tmp_path.buf);
			strbuf_release(&tmp_path);
			strbuf_release(&item_paths[i]);
		}
		packet_buf_flush(&reply);
		free(item_paths);

		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_MATERIALIZE_COUNT_MISMATCH: {
		/*
		 * Return more src_paths than items in the request.
		 * Parse request to count items, then return items+1 paths.
		 */
		size_t pos = 0;
		int in_header = 1;
		int nr_items = 0;
		int i;

		for (;;) {
			const char *line;
			size_t line_len;
			enum pktline_mem_status st;

			st = pktline_read_mem(request, request_len,
					      &pos, &line, &line_len);
			if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
				break;
			if (st == PKTLINE_MEM_DELIM) {
				if (!in_header)
					nr_items++;
				in_header = 0;
				continue;
			}
		}
		/* Last item (after last delim before flush) */
		if (!in_header)
			nr_items++;

		/* Return nr_items + 1 src_paths (mismatch) */
		packet_buf_write(&reply, "status=ok\n");
		for (i = 0; i < nr_items + 1; i++) {
			packet_buf_delim(&reply);
			packet_buf_write(&reply,
					 "source=0:0:/tmp/mismatch-%d\n", i);
		}
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_VALIDATE_REQUEST_MATERIALIZE: {
		/*
		 * Validate request structure (including command-phase pairing),
		 * then reply with proper materialize format (ok + 1 src_path).
		 */
		struct strbuf reason = STRBUF_INIT;

		if (validate_batch_request(request, request_len,
					   &reason)) {
			/* Valid: reply with materialize ok + 1 fake src_path */
			packet_buf_write(&reply, "status=ok\n");
			packet_buf_delim(&reply);
			packet_buf_write(&reply,
					 "source=0:0:/tmp/validate-ok\n");
			packet_buf_flush(&reply);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		} else {
			build_error_reply(&reply, reason.buf);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		}
		strbuf_release(&reason);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_CHECKIN_CONTENT: {
		size_t pos = 0;
		struct string_list inputs = STRING_LIST_INIT_DUP;
		size_t i;

		for (;;) {
			const char *line, *key, *val;
			size_t line_len, key_len, val_len;
			enum pktline_mem_status st = pktline_read_mem(request, request_len,
								     &pos, &line, &line_len);
			if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
				break;
			if (st == PKTLINE_MEM_DATA &&
			    !parse_kv(line, line_len, &key, &key_len, &val, &val_len) &&
			    kv_matches(key, key_len, "input_path"))
				string_list_append_nodup(&inputs, xmemdupz(val, val_len));
		}
		packet_buf_write(&reply, "status=ok\n");
		for (i = 0; i < inputs.nr; i++) {
			struct strbuf content = STRBUF_INIT;
			if (strbuf_read_file(&content, inputs.items[i].string, 0) < 0)
				die_errno("cannot read checkin input");
			packet_buf_delim(&reply);
			packet_buf_write_hex_pointer(&reply, content.buf);
			strbuf_release(&content);
		}
		packet_buf_flush(&reply);
		string_list_clear(&inputs, 0);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_CHECKIN_CONVERT_CHECKIN: {
		/*
		 * Parse item paths and return predictable LFS pointer bytes inline.
		 */
		size_t pos = 0;
		int in_header = 1;
		int nr_items = 0;
		struct strbuf *item_paths = NULL;
		int alloc_items = 0;
		struct strbuf cur_path = STRBUF_INIT;
		int i;

		/* Parse request to count items and extract paths */
		for (;;) {
			const char *line;
			size_t line_len;
			enum pktline_mem_status st;
			const char *key, *val;
			size_t key_len, val_len;

			st = pktline_read_mem(request, request_len,
					      &pos, &line, &line_len);
			if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
				break;
			if (st == PKTLINE_MEM_DELIM) {
				if (!in_header && cur_path.len) {
					ALLOC_GROW(item_paths, nr_items + 1,
						   alloc_items);
					strbuf_init(&item_paths[nr_items], 0);
					strbuf_addbuf(&item_paths[nr_items],
						      &cur_path);
					nr_items++;
				}
				in_header = 0;
				strbuf_reset(&cur_path);
				continue;
			}
			if (st != PKTLINE_MEM_DATA)
				continue;
			if (in_header)
				continue;
			if (!parse_kv(line, line_len, &key, &key_len,
				      &val, &val_len) &&
			    kv_matches(key, key_len, "path"))
				strbuf_add(&cur_path, val, val_len);
		}
		/* Save last item if any */
		if (!in_header && cur_path.len) {
			ALLOC_GROW(item_paths, nr_items + 1, alloc_items);
			strbuf_init(&item_paths[nr_items], 0);
			strbuf_addbuf(&item_paths[nr_items], &cur_path);
			nr_items++;
		}
		strbuf_release(&cur_path);

		if (!nr_items) {
			build_error_reply(&reply,
					  "no items in checkin_convert request");
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			free(item_paths);
			return ret;
		}

		/* Build reply: status=ok + inline hex pointers. */
		packet_buf_write(&reply, "status=ok\n");
		for (i = 0; i < nr_items; i++) {
			packet_buf_delim(&reply);
			packet_buf_write_hex_pointer(&reply, checkin_pointer);
			strbuf_release(&item_paths[i]);
		}
		packet_buf_flush(&reply);
		free(item_paths);

		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_CHECKIN_CONVERT_BAD_POINTER:
	case REPLY_CHECKIN_CONVERT_NON_HEX_POINTER:
		packet_buf_write(&reply, "status=ok\n");
		packet_buf_delim(&reply);
		packet_buf_write(&reply, "pointer=%s\n",
				 server_args.mode == REPLY_CHECKIN_CONVERT_BAD_POINTER ?
				 "abc" : "gg");
		packet_buf_flush(&reply);
		ret = reply_cb(reply_data, reply.buf, reply.len);
		strbuf_release(&reply);
		return ret;

	case REPLY_VALIDATE_REQUEST_CHECKIN_CONVERT: {
		/*
		 * Validate request structure (including command-phase pairing),
		 * then reply with proper checkin_convert format (ok + 1 pointer).
		 */
		struct strbuf reason = STRBUF_INIT;

		if (validate_batch_request(request, request_len,
					   &reason)) {
			packet_buf_write(&reply, "status=ok\n");
			packet_buf_delim(&reply);
			packet_buf_write_hex_pointer(&reply, checkin_pointer);
			packet_buf_flush(&reply);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		} else {
			build_error_reply(&reply, reason.buf);
			ret = reply_cb(reply_data, reply.buf, reply.len);
		}
		strbuf_release(&reason);
		strbuf_release(&reply);
		return ret;
	}

	case REPLY_ADMITTED_CHECKOUT:
	case REPLY_ORDERED_BATCH_CHECKOUT:
	case REPLY_LATER_PREFLIGHT_ERROR:
	case REPLY_LATER_MATERIALIZE_ERROR:
	case REPLY_BATCH_CHECKOUT: {
		/*
		 * Dual-phase handler for batch-first checkout proof.
		 * Detects the phase from the request header:
		 *   preflight → status=ok
		 *   materialize → status=ok + src_paths (same as materialize-checkout)
		 * This mode exercises the full preflight→preresolve→checkout flow.
		 */
		size_t pos = 0;
		int in_header = 1;
		int is_materialize = 0;
		int has_repo_root = 0;
		enum textil_ext_checkout_admission cur_admission =
			TEXTIL_EXT_CHECKOUT_MATERIALIZE;
		int nr_items = 0;
		struct {
			struct strbuf path;
			enum textil_ext_checkout_admission admission;
		} *items = NULL;
		int alloc_items = 0;
		struct strbuf cur_path = STRBUF_INIT;
		struct strbuf reason = STRBUF_INIT;

		if (!validate_batch_request(request, request_len, &reason)) {
			build_error_reply(&reply, reason.buf);
			strbuf_release(&reason);
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			return ret;
		}
		strbuf_release(&reason);

		/* First pass: detect phase and collect item paths */
		for (;;) {
			const char *line;
			size_t line_len;
			enum pktline_mem_status st;
			const char *key, *val;
			size_t key_len, val_len;

			st = pktline_read_mem(request, request_len,
					      &pos, &line, &line_len);
			if (st == PKTLINE_MEM_FLUSH || st == PKTLINE_MEM_ERROR)
				break;
			if (st == PKTLINE_MEM_DELIM) {
				if (!in_header && cur_path.len) {
					ALLOC_GROW(items, nr_items + 1, alloc_items);
					items[nr_items].path = cur_path;
					items[nr_items].admission = cur_admission;
					strbuf_init(&cur_path, 0);
					nr_items++;
				}
				in_header = 0;
				strbuf_reset(&cur_path);
				cur_admission = TEXTIL_EXT_CHECKOUT_MATERIALIZE;
				continue;
			}
			if (st != PKTLINE_MEM_DATA)
				continue;
			if (in_header) {
				if (!parse_kv(line, line_len, &key, &key_len,
					      &val, &val_len)) {
					if (kv_matches(key, key_len, "phase") &&
					    !strncmp(val, "materialize", val_len))
						is_materialize = 1;
					else if (kv_matches(key, key_len,
							    "repo_root") &&
						 val_len)
						has_repo_root = 1;
				}
				continue;
			}
			if (!parse_kv(line, line_len, &key, &key_len,
				      &val, &val_len)) {
				if (kv_matches(key, key_len, "path"))
					strbuf_add(&cur_path, val, val_len);
				else if (kv_matches(key, key_len, "checkout_admission"))
					parse_checkout_admission(val, val_len, &cur_admission);
			}
		}
		if (!in_header && cur_path.len) {
			ALLOC_GROW(items, nr_items + 1, alloc_items);
			items[nr_items].path = cur_path;
			items[nr_items].admission = cur_admission;
			strbuf_init(&cur_path, 0);
			nr_items++;
		}
		strbuf_release(&cur_path);
		/* Admission belongs to an item, never to the whole batch. */

		/* trace-log に request shape を記録する */
		if (server_args.trace_log_path) {
			FILE *fp = fopen(server_args.trace_log_path, "a");
			if (fp) {
				int seq = trace_request_seq++;
				fprintf(fp,
					"{\"seq\":%d,\"phase\":\"%s\","
					"\"items\":%d,\"request_bytes\":%lu,"
					"\"repo_root_present\":%s}\n",
					seq,
					is_materialize ? "materialize"
						       : "preflight",
					nr_items,
					(unsigned long)request_len,
					has_repo_root ? "true" : "false");
				fclose(fp);
			}
		}
		if ((!is_materialize &&
		     server_args.mode == REPLY_LATER_PREFLIGHT_ERROR &&
		     preflight_request_nr++ == 1) ||
		    (is_materialize &&
		     server_args.mode == REPLY_LATER_MATERIALIZE_ERROR &&
		     materialize_request_nr++ == 1)) {
			int i;
			build_error_reply(&reply, is_materialize ?
					  "later materialize slice failed" :
					  "later preflight slice failed");
			for (i = 0; i < nr_items; i++)
				strbuf_release(&items[i].path);
			free(items);
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			return ret;
		}


		if (!is_materialize) {
			/* One disposition per checkout candidate. */
			int i;
			packet_buf_write(&reply, "status=ok\n");
			for (i = 0; i < nr_items; i++) {
				packet_buf_delim(&reply);
				packet_buf_write(&reply, "disposition=%s\n",
					server_args.mode == REPLY_ADMITTED_CHECKOUT &&
					items[i].admission != TEXTIL_EXT_CHECKOUT_MATERIALIZE
						? "projected" : "materialize");
			}
			packet_buf_flush(&reply);
			for (i = 0; i < nr_items; i++)
				strbuf_release(&items[i].path);
			free(items);
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			return ret;
		}

		/* materialize: return ok + src_paths with temp files */
		{
			int i, tmp_fd;
			uint64_t offset = 0;
			struct strbuf tmp_path = STRBUF_INIT;
			strbuf_addf(&tmp_path, "%s/batch-mat-XXXXXX",
				    getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
			tmp_fd = mkstemp(tmp_path.buf);
			if (tmp_fd < 0)
				die_errno("cannot create test source spool");
			packet_buf_write(&reply, "status=ok\n");
			for (i = 0; i < nr_items; i++) {
				const char *content = "materialized-by-textil-batch\n";
				uint64_t length = strlen(content);
				write_in_full(tmp_fd, content, length);
				if (server_args.mode == REPLY_ORDERED_BATCH_CHECKOUT) {
					write_in_full(tmp_fd, items[i].path.buf, items[i].path.len);
					write_in_full(tmp_fd, "\n", 1);
					length += items[i].path.len + 1;
				}
				packet_buf_delim(&reply);
				packet_buf_write(&reply, "source=%"PRIu64":%"PRIu64":%s\n",
						 offset, length, tmp_path.buf);
				offset += length;
				strbuf_release(&items[i].path);
			}
			close(tmp_fd);
			strbuf_release(&tmp_path);
			packet_buf_flush(&reply);
			free(items);
			ret = reply_cb(reply_data, reply.buf, reply.len);
			strbuf_release(&reply);
			return ret;
		}
	}
	}

	BUG("unhandled reply_mode");
}

static int daemon__run_server(void)
{
	struct ipc_server_opts opts = {
		.nr_threads = server_args.nr_threads,
	};

	int ret = ipc_server_run(server_args.path, &opts, app_cb, NULL);
	if (ret == -2)
		error("socket/pipe already in use: '%s'", server_args.path);
	else if (ret == -1)
		error_errno("could not start server on: '%s'", server_args.path);
	return ret;
}

static start_bg_wait_cb bg_wait_cb;

static int bg_wait_cb(const struct child_process *cp UNUSED,
		      void *cb_data UNUSED)
{
	int s = ipc_get_active_state(server_args.path);

	switch (s) {
	case IPC_STATE__LISTENING:
		return 0;
	case IPC_STATE__NOT_LISTENING:
	case IPC_STATE__PATH_NOT_FOUND:
		return 1;
	default:
		return -1;
	}
}

static int daemon__start_server(const char *reply_mode_str)
{
	struct child_process cp = CHILD_PROCESS_INIT;
	enum start_bg_result sbgr;

	strvec_push(&cp.args, "test-tool");
	strvec_push(&cp.args, "textil-ext-executor-server");
	strvec_push(&cp.args, "run-daemon");
	strvec_pushf(&cp.args, "--name=%s", server_args.path);
	strvec_pushf(&cp.args, "--threads=%d", server_args.nr_threads);
	if (reply_mode_str)
		strvec_pushf(&cp.args, "--reply-mode=%s", reply_mode_str);
	if (server_args.trace_log_path)
		strvec_pushf(&cp.args, "--trace-log=%s",
			     server_args.trace_log_path);

	cp.no_stdin = 1;
	cp.no_stdout = 1;
	cp.no_stderr = 1;

	sbgr = start_bg_command(&cp, bg_wait_cb, NULL, server_args.max_wait_sec);

	switch (sbgr) {
	case SBGR_READY:
		return 0;
	default:
	case SBGR_ERROR:
	case SBGR_CB_ERROR:
		return error("daemon failed to start");
	case SBGR_TIMEOUT:
		return error("daemon not online yet");
	case SBGR_DIED:
		return error("daemon terminated");
	}
}

static int client__probe_server(void)
{
	enum ipc_active_state s = ipc_get_active_state(server_args.path);

	switch (s) {
	case IPC_STATE__LISTENING:
		return 0;
	case IPC_STATE__NOT_LISTENING:
		return error("no server listening at '%s'", server_args.path);
	case IPC_STATE__PATH_NOT_FOUND:
		return error("path not found '%s'", server_args.path);
	default:
		return error("other error for '%s'", server_args.path);
	}
}

static int client__stop_server(void)
{
	struct strbuf buf = STRBUF_INIT;
	struct ipc_client_connect_options options
		= IPC_CLIENT_CONNECT_OPTIONS_INIT;
	const char *quit_cmd = "quit";
	int ret;
	time_t time_limit, now;

	options.wait_if_busy = 1;
	options.wait_if_not_found = 0;

	ret = ipc_client_send_command(server_args.path, &options,
				      quit_cmd, strlen(quit_cmd), &buf);
	strbuf_release(&buf);

	if (ret)
		return error("failed to send quit to '%s'", server_args.path);

	time(&time_limit);
	time_limit += server_args.max_wait_sec;

	for (;;) {
		sleep_millisec(100);
		if (ipc_get_active_state(server_args.path)
		    != IPC_STATE__LISTENING)
			return 0;
		time(&now);
		if (now > time_limit)
			return error("daemon has not shutdown yet");
	}
}

int cmd__textil_ext_executor_server(int argc, const char **argv)
{
	const char *reply_mode_str = NULL;

	const char * const usage[] = {
		N_("test-tool textil-ext-executor-server <subcommand> [<options>]"),
		NULL
	};

	struct option options[] = {
		OPT_STRING(0, "name", &server_args.path, N_("name"),
			   N_("socket/pipe path")),
		OPT_STRING(0, "reply-mode", &reply_mode_str, N_("mode"),
			   N_("ok, rejected, error, invalid-pkt, echo, validate-request")),
		OPT_INTEGER(0, "threads", &server_args.nr_threads,
			    N_("server threads")),
		OPT_STRING(0, "trace-log", &server_args.trace_log_path,
			   N_("path"),
			   N_("NDJSON request-shape log (batch-checkout mode)")),
		OPT_INTEGER(0, "max-wait", &server_args.max_wait_sec,
			    N_("seconds to wait")),
		OPT_INTEGER(0, "items", &checkout_items,
			    N_("number of ordered checkout files to verify")),
		OPT_STRING(0, "path", &preflight_args.path, N_("path"),
			   N_("repo-relative path (send-preflight)")),
		OPT_BOOL(0, "path-inject-lf", &preflight_args.path_inject_lf,
			 N_("inject LF into path for validation testing")),
		OPT_STRING(0, "rule-id", &preflight_args.rule_id, N_("id"),
			   N_("matched rule id (send-preflight)")),
		OPT_STRING(0, "attr-filter", &preflight_args.attr_filter,
			   N_("val"), N_("gitattributes filter (send-preflight)")),
		OPT_STRING(0, "blob-oid", &preflight_args.blob_oid, N_("hex"),
			   N_("blob object id hex (send-preflight)")),
		OPT_STRING(0, "operation", &preflight_args.operation,
			   N_("name"), N_("operation name (send-preflight)")),
		OPT_STRING(0, "repo-root", &preflight_args.repo_root,
			   N_("dir"), N_("worktree root (send-preflight)")),
		OPT_BOOL(0, "strict", &preflight_args.strict,
			 N_("rule.strict flag (send-preflight)")),
		OPT_BOOL(0, "regular-file", &preflight_args.regular_file,
			 N_("is regular file (send-preflight)")),
		OPT_END()
	};

	if (argc < 2)
		usage_with_options(usage, options);

	if (argc == 2 && !strcmp(argv[1], "SUPPORTS_SIMPLE_IPC"))
		return 0;

	const char *subcmd = argv[1];

	argc--;
	argv++;
	argc = parse_options(argc, argv, NULL, options, usage, 0);

	if (reply_mode_str)
		server_args.mode = parse_reply_mode(reply_mode_str);

	if (!strcmp(subcmd, "checkout-temp-interrupt") ||
	    !strcmp(subcmd, "checkout-temp-terminate") ||
	    !strcmp(subcmd, "checkout-temp-publish")) {
		struct tempfile *temp = textil_ext_open_checkout_temp(server_args.path, 0666);
		if (!temp)
			die_errno("cannot create checkout temp");
		write_or_die(get_tempfile_fd(temp), "payload\n", 8);
		printf("%s\n", get_tempfile_path(temp));
		fflush(stdout);
		if (!strcmp(subcmd, "checkout-temp-publish")) {
			if (close_tempfile_gently(temp) ||
			    textil_ext_publish_checkout_temp(&temp, server_args.path))
				die_errno("cannot publish checkout temp");
			if (temp)
				BUG("published checkout temp remains registered");
			return 0;
		}
		raise(!strcmp(subcmd, "checkout-temp-interrupt") ? SIGINT : SIGTERM);
		die("interruption did not terminate the checkout");
	}

	if (!strcmp(subcmd, "worktree-patch-id")) {
		struct diff_options diffopt;
		struct object_id oid;
		const struct cache_entry *ce;
		int pos;

		setup_git_directory(the_repository);
		textil_ext_policy_init();
		if (repo_read_index(the_repository) < 0)
			die("cannot read index");
		pos = index_name_pos(the_repository->index, preflight_args.path,
				     strlen(preflight_args.path));
		if (pos < 0)
			die("path is not in the index");
		ce = the_repository->index->cache[pos];
		repo_diff_setup(the_repository, &diffopt);
		diff_change(&diffopt, ce->ce_mode, ce->ce_mode, &ce->oid,
			    null_oid(the_repository->hash_algo), 1, 0,
			    ce->name, 0, 0);
		diffcore_std(&diffopt);
		if (diff_flush_patch_id(&diffopt, &oid, 1))
			return 1;
		printf("%s\n", oid_to_hex(&oid));
		return 0;
	}

	if (!strcmp(subcmd, "verify-checkout")) {
		struct strbuf path = STRBUF_INIT;
		struct strbuf expected = STRBUF_INIT;
		struct strbuf actual = STRBUF_INIT;
		int i, failed = 0;

		if (checkout_items <= 0)
			die("verify-checkout requires --items greater than zero");
		for (i = 1; i <= checkout_items; i++) {
			strbuf_reset(&path);
			strbuf_reset(&expected);
			strbuf_reset(&actual);
			strbuf_addf(&path, "assets/file%05d.bin", i);
			strbuf_addf(&expected, "materialized-by-textil-batch\n%s\n",
				    path.buf);
			if (strbuf_read_file(&actual, path.buf, 0) < 0 ||
			    strbuf_cmp(&actual, &expected)) {
				error("incorrect materialized content for %s", path.buf);
				failed = 1;
				break;
			}
		}
		strbuf_release(&path);
		strbuf_release(&expected);
		strbuf_release(&actual);
		return failed;
	}

	if (!strcmp(subcmd, "run-daemon"))
		return !!daemon__run_server();

	if (!strcmp(subcmd, "start-daemon"))
		return !!daemon__start_server(reply_mode_str);

	if (!strcmp(subcmd, "is-active"))
		return !!client__probe_server();

	if (!strcmp(subcmd, "resolve-worktree-root")) {
		struct strbuf root = STRBUF_INIT;

		setup_git_directory(the_repository);
		textil_ext_resolve_worktree_root(&root);
		printf("%s\n", root.buf);
		strbuf_release(&root);
		return 0;
	}

	if (!strcmp(subcmd, "stop-daemon")) {
		if (client__probe_server())
			return 1;
		return !!client__stop_server();
	}

	/*
	 * send-preflight: invoke textil_ext_execute_takeover_batch() with
	 * a 1-item PREFLIGHT batch constructed from parse-options inputs.
	 * Uses TEXTIL_GIT_EXT_ENDPOINT from env.
	 * stdout contract mirrors send-materialize / send-checkin-convert:
	 *   status=ok|rejected|error|not-implemented
	 *   message=<err> (if any)
	 * Non-OK returns nonzero.
	 */
	if (!strcmp(subcmd, "send-preflight")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct strbuf err_buf = STRBUF_INIT;
		enum textil_ext_executor_status st;

		if (!preflight_args.path && !preflight_args.path_inject_lf)
			die("send-preflight requires --path or --path-inject-lf");

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));

		if (preflight_args.path_inject_lf) {
			/* pathにLFを含む文字列を内部生成する */
			struct strbuf lf_path = STRBUF_INIT;
			strbuf_addstr(&lf_path, preflight_args.path
				      ? preflight_args.path : "bad");
			strbuf_addch(&lf_path, '\n');
			strbuf_addstr(&lf_path, "file.bin");
			item.path = strbuf_detach(&lf_path, NULL);
		} else {
			item.path = xstrdup(preflight_args.path);
		}
		item.rule_id = preflight_args.rule_id;
		item.attr_filter = xstrdup(preflight_args.attr_filter);
		item.blob_oid = xstrdup(preflight_args.blob_oid);
		item.input_path = NULL;
		item.is_regular_file = preflight_args.regular_file;
		item.strict = preflight_args.strict;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		batch.phase = TEXTIL_EXT_EXEC_PHASE_PREFLIGHT;
		batch.operation = preflight_args.operation;
		batch.repo_root = preflight_args.repo_root;
		batch.items = &item;
		batch.nr_items = 1;

		st = textil_ext_execute_takeover_batch(&batch, &err_buf);

		switch (st) {
		case TEXTIL_EXT_EXECUTOR_OK:
			printf("status=ok\n");
			break;
		case TEXTIL_EXT_EXECUTOR_REJECTED:
			printf("status=rejected\n");
			break;
		case TEXTIL_EXT_EXECUTOR_NOT_IMPLEMENTED:
			printf("status=not-implemented\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ERROR:
			printf("status=error\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET:
			printf("status=endpoint-unset\n");
			break;
		case TEXTIL_EXT_EXECUTOR_CONNECT_FAILED:
			printf("status=connect-failed\n");
			break;
		case TEXTIL_EXT_EXECUTOR_INVALID:
			printf("status=invalid\n");
			break;
		}
		if (err_buf.len)
			printf("message=%s\n", err_buf.buf);

		free(item.path);
		free(item.attr_filter);
		free(item.blob_oid);
		strbuf_release(&err_buf);
		return (st != TEXTIL_EXT_EXECUTOR_OK) ? 1 : 0;
	}

	/*
	 * send-materialize: invoke textil_ext_resolve_materialize_batch()
	 * with a fake 1-item batch.
	 * Uses TEXTIL_GIT_EXT_ENDPOINT from env (must be set).
	 * Prints executor status, src_paths, and any error message to stdout.
	 */
	if (!strcmp(subcmd, "send-materialize")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct textil_ext_materialize_batch_result result;
		struct strbuf err_buf = STRBUF_INIT;
		enum textil_ext_executor_status st;
		int i;

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));
		textil_ext_materialize_batch_result_init(&result);

		item.path = xstrdup("test/a.bin");
		item.rule_id = "lfs-takeover";
		item.attr_filter = xstrdup("lfs");
		item.blob_oid = xstrdup("aabbccdd00112233445566778899aabbccddeeff");
		item.is_regular_file = 1;
		item.strict = 1;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		batch.phase = TEXTIL_EXT_EXEC_PHASE_MATERIALIZE;
		batch.operation = "checkout";
		batch.repo_root = "/tmp/fake-repo";
		batch.items = &item;
		batch.nr_items = 1;

		st = textil_ext_resolve_materialize_batch(&batch, &result,
							 &err_buf);

		switch (st) {
		case TEXTIL_EXT_EXECUTOR_OK:
			printf("status=ok\n");
			break;
		case TEXTIL_EXT_EXECUTOR_REJECTED:
			printf("status=rejected\n");
			break;
		case TEXTIL_EXT_EXECUTOR_NOT_IMPLEMENTED:
			printf("status=not-implemented\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ERROR:
			printf("status=error\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET:
			printf("status=endpoint-unset\n");
			break;
		case TEXTIL_EXT_EXECUTOR_CONNECT_FAILED:
			printf("status=connect-failed\n");
			break;
		case TEXTIL_EXT_EXECUTOR_INVALID:
			printf("status=invalid\n");
			break;
		}
		for (i = 0; i < result.sources.nr; i++)
			printf("src_path=%s\n", result.sources.items[i].string);
		if (err_buf.len)
			printf("message=%s\n", err_buf.buf);

		free(item.path);
		free(item.attr_filter);
		free(item.blob_oid);
		textil_ext_materialize_batch_result_release(&result);
		strbuf_release(&err_buf);
		return (st != TEXTIL_EXT_EXECUTOR_OK) ? 1 : 0;
	}

	/*
	 * send-preflight-wrong-phase: call textil_ext_execute_takeover_batch()
	 * with phase=MATERIALIZE.  This is a programming error and must
	 * trigger BUG() / SIGABRT.  Used to verify the preflight-only
	 * API contract.
	 */
	if (!strcmp(subcmd, "send-preflight-wrong-phase")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct strbuf err_buf = STRBUF_INIT;

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));

		item.path = xstrdup("test/a.bin");
		item.rule_id = "lfs-takeover";
		item.attr_filter = xstrdup("lfs");
		item.blob_oid = xstrdup("aabbccdd00112233445566778899aabbccddeeff");
		item.is_regular_file = 1;
		item.strict = 1;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		/* Deliberately wrong phase: materialize instead of preflight */
		batch.phase = TEXTIL_EXT_EXEC_PHASE_MATERIALIZE;
		batch.operation = "checkout";
		batch.repo_root = "/tmp/fake-repo";
		batch.items = &item;
		batch.nr_items = 1;

		/* This must BUG() and abort — should never return */
		textil_ext_execute_takeover_batch(&batch, &err_buf);

		/* If we reach here, the BUG guard is broken */
		die("BUG guard did not fire for non-preflight phase");
	}

	/*
	 * send-checkin-convert: invoke textil_ext_execute_checkin_convert_batch()
	 * with a fake 1-item batch.
	 * Uses TEXTIL_GIT_EXT_ENDPOINT from env (must be set).
	 * Prints executor status, pointers, and any error message to stdout.
	 */
	if (!strcmp(subcmd, "send-checkin-convert")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct string_list pointers = STRING_LIST_INIT_DUP;
		struct strbuf err_buf = STRBUF_INIT;
		enum textil_ext_executor_status st;
		struct strbuf tmp_input = STRBUF_INIT;
		int tmp_fd, i;

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));

		/* Create a temp input file for the checkin_convert */
		strbuf_addf(&tmp_input, "%s/cc-input-XXXXXX",
			    getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
		tmp_fd = mkstemp(tmp_input.buf);
		if (tmp_fd >= 0) {
			const char *data = "fake-binary-content-for-test";
			write_in_full(tmp_fd, data, strlen(data));
			close(tmp_fd);
		}

		item.path = xstrdup("test/a.bin");
		item.rule_id = "lfs-takeover";
		item.attr_filter = xstrdup("lfs");
		item.blob_oid = NULL;
		item.input_path = strbuf_detach(&tmp_input, NULL);
		item.is_regular_file = 1;
		item.strict = 1;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		batch.phase = TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT;
		batch.operation = "checkin";
		batch.repo_root = "/tmp/fake-repo";
		batch.items = &item;
		batch.nr_items = 1;

		st = textil_ext_execute_checkin_convert_batch(&batch, &pointers,
							      NULL, &err_buf);

		switch (st) {
		case TEXTIL_EXT_EXECUTOR_OK:
			printf("status=ok\n");
			break;
		case TEXTIL_EXT_EXECUTOR_REJECTED:
			printf("status=rejected\n");
			break;
		case TEXTIL_EXT_EXECUTOR_NOT_IMPLEMENTED:
			printf("status=not-implemented\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ERROR:
			printf("status=error\n");
			break;
		case TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET:
			printf("status=endpoint-unset\n");
			break;
		case TEXTIL_EXT_EXECUTOR_CONNECT_FAILED:
			printf("status=connect-failed\n");
			break;
		case TEXTIL_EXT_EXECUTOR_INVALID:
			printf("status=invalid\n");
			break;
		}
		for (i = 0; i < pointers.nr; i++)
			printf("pointer=%s\n", pointers.items[i].string);
		if (err_buf.len)
			printf("message=%s\n", err_buf.buf);

		if (item.input_path)
			unlink(item.input_path);
		free(item.path);
		free(item.attr_filter);
		free(item.input_path);
		string_list_clear(&pointers, 0);
		strbuf_release(&err_buf);
		return (st != TEXTIL_EXT_EXECUTOR_OK) ? 1 : 0;
	}

	/*
	 * send-checkin-convert-wrong-phase: call textil_ext_execute_checkin_convert_batch()
	 * with phase=PREFLIGHT.  This is a programming error and must
	 * trigger BUG() / exit(99).
	 */
	if (!strcmp(subcmd, "send-checkin-convert-wrong-phase")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct string_list pointers = STRING_LIST_INIT_DUP;
		struct strbuf err_buf = STRBUF_INIT;

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));

		item.path = xstrdup("test/a.bin");
		item.rule_id = "lfs-takeover";
		item.attr_filter = xstrdup("lfs");
		item.blob_oid = NULL;
		item.input_path = xstrdup("/tmp/fake-input");
		item.is_regular_file = 1;
		item.strict = 1;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		/* Deliberately wrong phase: preflight instead of checkin_convert */
		batch.phase = TEXTIL_EXT_EXEC_PHASE_PREFLIGHT;
		batch.operation = "checkin";
		batch.repo_root = "/tmp/fake-repo";
		batch.items = &item;
		batch.nr_items = 1;

		/* This must BUG() and abort — should never return */
		textil_ext_execute_checkin_convert_batch(&batch, &pointers, NULL, &err_buf);

		/* If we reach here, the BUG guard is broken */
		die("BUG guard did not fire for non-checkin_convert phase");
	}

	/*
	 * send-materialize-wrong-phase: call textil_ext_resolve_materialize_batch()
	 * with phase=PREFLIGHT.  This is a programming error and must
	 * trigger BUG() / exit(99).  Used to verify the materialize-only
	 * API contract (symmetric with send-preflight-wrong-phase).
	 */
	if (!strcmp(subcmd, "send-materialize-wrong-phase")) {
		struct textil_ext_takeover_batch batch;
		struct textil_ext_takeover_item item;
		struct textil_ext_materialize_batch_result result;
		struct strbuf err_buf = STRBUF_INIT;

		memset(&batch, 0, sizeof(batch));
		memset(&item, 0, sizeof(item));
		textil_ext_materialize_batch_result_init(&result);

		item.path = xstrdup("test/a.bin");
		item.rule_id = "lfs-takeover";
		item.attr_filter = xstrdup("lfs");
		item.blob_oid = xstrdup("aabbccdd00112233445566778899aabbccddeeff");
		item.is_regular_file = 1;
		item.strict = 1;
		item.capabilities = NULL;
		item.nr_capabilities = 0;

		/* Deliberately wrong phase: preflight instead of materialize */
		batch.phase = TEXTIL_EXT_EXEC_PHASE_PREFLIGHT;
		batch.operation = "checkout";
		batch.repo_root = "/tmp/fake-repo";
		batch.items = &item;
		batch.nr_items = 1;

		/* This must BUG() and abort — should never return */
		textil_ext_resolve_materialize_batch(&batch, &result, &err_buf);

		/* If we reach here, the BUG guard is broken */
		die("BUG guard did not fire for non-materialize phase");
	}

	die("unknown subcommand: '%s'", subcmd);
}

#endif /* SUPPORTS_SIMPLE_IPC */
