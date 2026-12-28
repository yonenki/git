#define USE_THE_REPOSITORY_VARIABLE

#include "git-compat-util.h"
#include "textil-ext-executor.h"
#include "textil-ext-policy.h"
#include "gettext.h"
#include "pkt-line.h"
#include "strbuf.h"
#include "string-list.h"
#include "read-cache-ll.h"
#include "unpack-trees.h"
#include "repository.h"
#include "convert.h"
#include "alloc.h"
#include "copy.h"
#include "hex.h"
#include "abspath.h"
#include "object-file.h"
#include "odb.h"
#include "trace.h"
#include "trace2.h"
#include "strmap.h"
#include "parse.h"
#include "tempfile.h"

#ifdef SUPPORTS_SIMPLE_IPC
#include "simple-ipc.h"
#endif

#define ENV_TRACE_FILE "TEXTIL_GIT_EXT_TRACE_FILE"
#define ENV_OPERATION_ID "TEXTIL_GIT_EXT_OPERATION_ID"

static const char *phase_to_string(enum textil_ext_executor_phase phase);
static char *make_cache_key(const char *path, const char *oid_hex);
static struct strmap placeholder_cache = STRMAP_INIT;

int textil_ext_identity_conversion(const struct conv_attrs *ca)
{
	return ca->crlf_action == CRLF_BINARY && !ca->ident &&
		!ca->working_tree_encoding;
}

int textil_ext_placeholder_cache_lookup(const char *path, const char *oid_hex)
{
	char *key = make_cache_key(path, oid_hex);
	int found = strmap_contains(&placeholder_cache, key);
	free(key);
	return found;
}

/* --- Env helper --------------------------------------------------------- */

static const char *endpoint_from_env(struct strbuf *err)
{
	const char *ep = getenv(TEXTIL_GIT_EXT_ENDPOINT);

	if (!ep || !*ep) {
		strbuf_addstr(err,
			_("textil-ext: TEXTIL_GIT_EXT_ENDPOINT is not set; "
			  "cannot dispatch takeover batch"));
		return NULL;
	}
	return ep;
}

static void trace_json_string(FILE *fp, const char *value)
{
	const unsigned char *p;

	fputc('"', fp);
	if (!value)
		value = "";
	for (p = (const unsigned char *)value; *p; p++) {
		switch (*p) {
		case '\\':
			fputs("\\\\", fp);
			break;
		case '"':
			fputs("\\\"", fp);
			break;
		case '\n':
			fputs("\\n", fp);
			break;
		case '\r':
			fputs("\\r", fp);
			break;
		case '\t':
			fputs("\\t", fp);
			break;
		default:
			if (*p < 0x20)
				fprintf(fp, "\\u%04x", (unsigned)*p);
			else
				fputc(*p, fp);
		}
	}
	fputc('"', fp);
}

static const char *executor_status_name(enum textil_ext_executor_status status)
{
	switch (status) {
	case TEXTIL_EXT_EXECUTOR_OK:
		return "ok";
	case TEXTIL_EXT_EXECUTOR_REJECTED:
		return "rejected";
	case TEXTIL_EXT_EXECUTOR_NOT_IMPLEMENTED:
		return "not_implemented";
	case TEXTIL_EXT_EXECUTOR_ERROR:
		return "error";
	case TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET:
		return "endpoint_unset";
	case TEXTIL_EXT_EXECUTOR_CONNECT_FAILED:
		return "connect_failed";
	case TEXTIL_EXT_EXECUTOR_INVALID:
		return "invalid";
	}
	return "unknown";
}

#ifdef SUPPORTS_SIMPLE_IPC
/*
 * One controller round trip, visible in trace2 as a "textil-ext" region
 * named after the phase with the batch size, so request counts and their
 * cost can be read from GIT_TRACE2_EVENT without the Textil trace file.
 */
static enum textil_ext_executor_status send_controller_request(
	const struct textil_ext_takeover_batch *batch,
	const char *endpoint,
	const struct ipc_client_connect_options *options,
	const struct strbuf *request,
	struct strbuf *answer)
{
	const char *phase = phase_to_string(batch->phase);
	struct ipc_client_connection *connection = NULL;
	enum textil_ext_executor_status status;

	trace2_region_enter("textil-ext", phase, the_repository);
	trace2_data_intmax("textil-ext", the_repository, "items",
			   batch->nr_items);
	if (ipc_client_try_connect(endpoint, options, &connection) != IPC_STATE__LISTENING)
		status = TEXTIL_EXT_EXECUTOR_CONNECT_FAILED;
	else {
		status = ipc_client_send_command_to_connection(
			connection, request->buf, request->len, answer) ?
			TEXTIL_EXT_EXECUTOR_ERROR : TEXTIL_EXT_EXECUTOR_OK;
		ipc_client_close_connection(connection);
	}
	trace2_region_leave("textil-ext", phase, the_repository);
	return status;
}
#endif

static void trace_batch_roundtrip(
	const struct textil_ext_takeover_batch *batch,
	const char *endpoint,
	enum textil_ext_executor_status status,
	const char *message,
	uint64_t start_ns)
{
	const char *trace_path = getenv(ENV_TRACE_FILE);
	const char *operation_id = getenv(ENV_OPERATION_ID);
	FILE *fp;
	uint64_t end_ns;

	if (!trace_path || !*trace_path || !operation_id || !*operation_id || !batch)
		return;

	fp = fopen(trace_path, "ab");
	if (!fp)
		return;

	end_ns = (uint64_t)getnanotime();
	fputs("{\"source\":\"git_ext\",\"category\":\"controller\",\"event\":\"ipc_roundtrip\"", fp);
	fputs(",\"operation_id\":", fp);
	trace_json_string(fp, operation_id);
	fputs(",\"ts_ns\":\"", fp);
	fprintf(fp, "%llu", (unsigned long long)end_ns);
	fputs("\"", fp);
	fputs(",\"phase\":", fp);
	trace_json_string(fp, phase_to_string(batch->phase));
	fputs(",\"operation\":", fp);
	trace_json_string(fp, batch->operation);
	fputs(",\"items\":", fp);
	fprintf(fp, "%d", batch->nr_items);
	fputs(",\"status\":", fp);
	trace_json_string(fp, executor_status_name(status));
	fputs(",\"start_ns\":\"", fp);
	fprintf(fp, "%llu", (unsigned long long)start_ns);
	fputs("\"", fp);
	fputs(",\"end_ns\":\"", fp);
	fprintf(fp, "%llu", (unsigned long long)end_ns);
	fputs("\"", fp);
	if (endpoint && *endpoint) {
		fputs(",\"endpoint\":", fp);
		trace_json_string(fp, endpoint);
	}
	if (message && *message) {
		fputs(",\"message\":", fp);
		trace_json_string(fp, message);
	}
	fputs("}\n", fp);
	fclose(fp);
}

/* --- pkt-line request builder ------------------------------------------- */

static const char *phase_to_string(enum textil_ext_executor_phase phase)
{
	switch (phase) {
	case TEXTIL_EXT_EXEC_PHASE_PREFLIGHT:
		return "preflight";
	case TEXTIL_EXT_EXEC_PHASE_MATERIALIZE:
	case TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE:
		return "materialize";
	case TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT:
		return "checkin_convert";
	}
	BUG("unknown executor phase: %d", (int)phase);
}

/*
 * Validate a request value for pkt-line emission.
 *
 * Rejects characters that would break pkt-line framing or cause
 * protocol confusion: NUL (truncation), LF (line injection),
 * CR (line injection), and DEL (0x7F). Git for Windows may present
 * LF/CR in path names as U+F00A/U+F00D private-use code points; those
 * are rejected as LF/CR equivalents.
 * TAB and other control characters are permitted for Git path
 * compatibility (Git allows TAB in filenames).
 *
 * Returns 0 on success, -1 if the value contains a forbidden character.
 * On failure, appends a diagnostic to err.
 */
static int validate_request_value(const char *key, const char *value,
				  struct strbuf *err)
{
	const unsigned char *p;

	if (!value)
		BUG("validate_request_value called with NULL value for key '%s'", key);

	for (p = (const unsigned char *)value; *p; p++) {
		if (*p == '\n' || *p == '\r' || *p == 0x7F) {
			strbuf_addf(err,
				_("textil-ext: request value for '%s' contains "
				  "forbidden character 0x%02x at byte %lu"),
				key, (unsigned)*p,
				(unsigned long)(p - (const unsigned char *)value));
			return -1;
		}
		if (p[1] && p[2] &&
		    *p == 0xEF && p[1] == 0x80 &&
		    (p[2] == 0x8A || p[2] == 0x8D)) {
			strbuf_addf(err,
				_("textil-ext: request value for '%s' contains "
				  "forbidden character U+F00%X at byte %lu"),
				key, (unsigned)(p[2] & 0x0F),
				(unsigned long)(p - (const unsigned char *)value));
			return -1;
		}
	}
	return 0;
}

/*
 * Build a phase-specific pkt-line v1 takeover request.
 *
 * Paths and metadata are validated before emission.
 * Returns 0 on success, -1 on validation error (message appended to err).
 *
 * Format:
 *   <pkt> version=1
 *   <pkt> command=preflight_batch|materialize_batch|checkin_convert_batch
 *   <pkt> phase=<phase>
 *   <pkt> operation=<operation>
 *   <pkt> repo_root=<path>          (optional, omitted when NULL)
 *   checkout_file only:
 *   <pkt> output_process=<pid>
 *   <pkt> output_handle=<handle>
 *   <pkt> output_index=recorded|unrecorded
 *   <pkt> output_replaced_mtime_sec=<u32>  (recorded only; see
 *                                   struct textil_ext_output_index)
 *   <delim>                         (start first item)
 *   <pkt> path=<path>
 *   <pkt> rule_id=<id>
 *   <pkt> attr_filter=<value>       (optional)
 *   <pkt> is_regular_file=true|false
 *   <pkt> strict=true|false
 *   <pkt> capability=<cap>          (repeated for each capability)
 *   <delim>                         (start next item, if any)
 *   ...
 *   <flush>
 */
static const char *command_for_phase(enum textil_ext_executor_phase phase)
{
	switch (phase) {
	case TEXTIL_EXT_EXEC_PHASE_PREFLIGHT:
		return "preflight_batch";
	case TEXTIL_EXT_EXEC_PHASE_MATERIALIZE:
		return "materialize_batch";
	case TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE:
		return "checkout_file";
	case TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT:
		return "checkin_convert_batch";
	}
	BUG("unknown executor phase for command: %d", (int)phase);
}

static const char *checkout_admission_to_string(
	enum textil_ext_checkout_admission admission)
{
	switch (admission) {
	case TEXTIL_EXT_CHECKOUT_MATERIALIZE:
		return "materialize";
	case TEXTIL_EXT_CHECKOUT_VERIFIED_TWO_TREE:
		return "verified_two_tree";
	case TEXTIL_EXT_CHECKOUT_VERIFIED_INITIAL_ABSENCE:
		return "verified_initial_absence";
	}
	BUG("unknown checkout admission: %d", (int)admission);
}

static int build_batch_header(
	const struct textil_ext_takeover_batch *batch,
	struct strbuf *out,
	struct strbuf *err)
{
	const char *operation_id = getenv("TEXTIL_GIT_EXT_OPERATION_ID");
	const char *projection_workspace = getenv("TEXTIL_GIT_EXT_PROJECTION_WORKSPACE");

	/* Validate header values */
	if (validate_request_value("operation", batch->operation, err))
		return -1;
	if (batch->repo_root &&
	    validate_request_value("repo_root", batch->repo_root, err))
		return -1;
	if (operation_id &&
	    validate_request_value("operation_id", operation_id, err))
		return -1;
	if (projection_workspace &&
	    validate_request_value("projection_workspace", projection_workspace, err))
		return -1;

	/* Header fields */
	packet_buf_write(out, "version=1\n");
	packet_buf_write(out, "command=%s\n", command_for_phase(batch->phase));
	packet_buf_write(out, "phase=%s\n", phase_to_string(batch->phase));
	packet_buf_write(out, "operation=%s\n", batch->operation);
	if (batch->repo_root)
		packet_buf_write(out, "repo_root=%s\n", batch->repo_root);
	if (operation_id)
		packet_buf_write(out, "operation_id=%s\n", operation_id);
	if (projection_workspace)
		packet_buf_write(out, "projection_workspace=%s\n", projection_workspace);
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT &&
	    batch->deferred_durability)
		packet_buf_write(out, "durability=deferred\n");
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT &&
	    batch->hash_only)
		packet_buf_write(out, "content=hash\n");
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE) {
		packet_buf_write(out, "output_process=%lu\n", batch->output_process);
		packet_buf_write(out, "output_handle=%"PRIu64"\n", batch->output_handle);
		packet_buf_write(out, "output_index=%s\n",
				 batch->output_index.recorded ? "recorded" : "unrecorded");
		if (batch->output_index.recorded &&
		    batch->output_index.has_replaced_mtime)
			packet_buf_write(out, "output_replaced_mtime_sec=%"PRIu32"\n",
					 batch->output_index.replaced_mtime_sec);
	}

	return 0;
}

static int build_batch_item(
	const struct textil_ext_takeover_batch *batch,
	const struct textil_ext_takeover_item *item,
	struct strbuf *out,
	struct strbuf *err)
{
	int j;
	/* Validate item values before emission */
	if (validate_request_value("path", item->path, err))
		return -1;
	if (validate_request_value("rule_id", item->rule_id, err))
		return -1;
	if (item->attr_filter &&
	    validate_request_value("attr_filter", item->attr_filter, err))
		return -1;
	/*
	 * Phase-specific required fields:
	 *   preflight/materialize: blob_oid required, input_path absent
	 *   checkin_convert: input_path required, blob_oid absent
	 */
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT) {
		if (!item->input_path)
			BUG("checkin_convert item missing input_path");
		if (validate_request_value("input_path", item->input_path, err))
			return -1;
	} else {
		if (!item->blob_oid)
			BUG("preflight/materialize item missing blob_oid");
		if (validate_request_value("blob_oid", item->blob_oid, err))
			return -1;
	}
	if (item->old_blob_oid &&
	    validate_request_value("old_blob_oid", item->old_blob_oid, err))
		return -1;
	for (j = 0; j < item->nr_capabilities; j++) {
		if (validate_request_value("capability", item->capabilities[j], err))
			return -1;
	}

	packet_buf_delim(out);
	packet_buf_write(out, "path=%s\n", item->path);
	packet_buf_write(out, "rule_id=%s\n", item->rule_id);
	if (item->attr_filter)
		packet_buf_write(out, "attr_filter=%s\n", item->attr_filter);
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT)
		packet_buf_write(out, "input_path=%s\n", item->input_path);
	else {
		packet_buf_write(out, "blob_oid=%s\n", item->blob_oid);
		if (item->pointer_hex)
			packet_buf_write(out, "pointer_hex=%s\n", item->pointer_hex);
	}
	if (item->old_blob_oid)
		packet_buf_write(out, "old_blob_oid=%s\n", item->old_blob_oid);
	if (batch->phase == TEXTIL_EXT_EXEC_PHASE_PREFLIGHT)
		packet_buf_write(out, "checkout_admission=%s\n",
				 checkout_admission_to_string(item->checkout_admission));
	packet_buf_write(out, "is_regular_file=%s\n", item->is_regular_file ? "true" : "false");
	packet_buf_write(out, "strict=%s\n", item->strict ? "true" : "false");
	for (j = 0; j < item->nr_capabilities; j++)
		packet_buf_write(out, "capability=%s\n", item->capabilities[j]);
	return 0;
}

/*
 * Build only a contiguous request slice, including the final flush in its
 * byte budget. An item crossing the boundary is rolled back, not split.
 * The caller keeps ownership of the borrowed item array.
 */
static int build_batch_request(
	const struct textil_ext_takeover_batch *batch,
	int start,
	struct strbuf *out,
	int *nr_items,
	struct strbuf *err)
{
	size_t max_bytes = TEXTIL_EXT_MAX_REQUEST_BYTES;
	int i;

	if (batch->phase != TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT)
		max_bytes = git_env_ulong("GIT_TEST_TEXTIL_EXT_MAX_REQUEST_BYTES",
					  TEXTIL_EXT_MAX_REQUEST_BYTES);
	/* A test override may tighten, never relax, the controller boundary. */
	if (max_bytes > TEXTIL_EXT_MAX_REQUEST_BYTES)
		max_bytes = TEXTIL_EXT_MAX_REQUEST_BYTES;
	if (build_batch_header(batch, out, err))
		return -1;
	if (max_bytes < 4 || out->len > max_bytes - 4) {
		strbuf_addf(err, _("textil-ext: request header exceeds %lu byte budget"),
			    (unsigned long)max_bytes);
		return -1;
	}

	*nr_items = 0;
	for (i = start; i < batch->nr_items; i++) {
		size_t before = out->len;

		if (build_batch_item(batch, &batch->items[i], out, err))
			return -1;
		if (out->len > max_bytes - 4) {
			strbuf_setlen(out, before);
			if (!*nr_items ||
			    batch->phase == TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT) {
				strbuf_addf(err,
					_("textil-ext: request item '%s' exceeds %lu byte budget"),
					batch->items[i].path, (unsigned long)max_bytes);
				return -1;
			}
			break;
		}
		(*nr_items)++;
	}
	packet_buf_flush(out);
	return 0;
}

/* --- pkt-line reply parser ---------------------------------------------- */

/*
 * Replies scale with the requested item count. Structural parsing owns
 * validation: bounded individual fields, known unique keys, valid framing
 * and exactly one ordered result per requested item. There is deliberately
 * no fixed aggregate reply-size ceiling.
 */
#define TEXTIL_EXT_MAX_MESSAGE_LEN 4096
#define TEXTIL_EXT_MAX_SRC_PATH_LEN 4096

/*
 * In-memory pkt-line reader.
 *
 * Git's packet_read_with_status() can die() on malformed input,
 * even with PACKET_READ_GENTLE_ON_READ_ERROR for certain conditions
 * (e.g. bad hex chars, length 1-3).  Since the executor must NOT die
 * on malformed replies, we parse pkt-lines ourselves from the
 * in-memory IPC response buffer.
 */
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

/*
 * Validate the pathname of a materialize source descriptor.
 *
 * Rules:
 * - Must be an absolute path (starts with '/' or Windows drive letter)
 * - Must not contain forbidden characters: NUL (implicit), LF, CR, DEL (0x7F)
 * - Must not exceed TEXTIL_EXT_MAX_SRC_PATH_LEN
 *
 * Returns 0 on success, -1 on validation failure.
 */
static int validate_src_path(const char *path, size_t path_len)
{
	size_t k;

	if (!path_len)
		return -1;
	if (path_len > TEXTIL_EXT_MAX_SRC_PATH_LEN)
		return -1;

	/*
	 * Must be absolute.
	 *
	 * Keep this aligned with the backend-side src_path contract:
	 *   - Unix absolute: /tmp/file
	 *   - Windows drive-absolute: C:\path or C:/path
	 *   - Windows verbatim / UNC prefixes: \\?\C:\path, \\server\share\path
	 *
	 * ex-git is always launched by the backend, and on Windows the
	 * controller may canonicalize LFS object paths into verbatim form.
	 * Rejecting those here turns valid controller replies into
	 * "invalid response from endpoint" during checkout/materialize.
	 */
	if (path[0] != '/' &&
	    !(path_len >= 3 &&
	      ((path[0] >= 'A' && path[0] <= 'Z') ||
	       (path[0] >= 'a' && path[0] <= 'z')) &&
	      path[1] == ':' && (path[2] == '\\' || path[2] == '/')) &&
	    !(path_len >= 2 && path[0] == '\\' && path[1] == '\\'))
		return -1;

	/* Forbidden characters: LF, CR, DEL */
	for (k = 0; k < path_len; k++) {
		unsigned char c = (unsigned char)path[k];
		if (c == '\n' || c == '\r' || c == 0x7F)
			return -1;
	}

	return 0;
}

static int validate_pointer_hex(const char *value, size_t len)
{
	size_t i;
	if (len % 2)
		return -1;
	for (i = 0; i < len; i++)
		if (!isxdigit((unsigned char)value[i]))
			return -1;
	return 0;
}
/* Protocol boundary: two decimal fields precede the absolute pathname.
 * A Windows drive ':' is therefore unambiguous. */
static struct textil_ext_source *parse_source(const char *value, size_t len)
{
	const char *cursor = value, *end = value + len;
	uint64_t fields[2] = { 0, 0 };
	struct textil_ext_source *source;
	for (int i = 0; i < 2; i++) {
		int digits = 0;
		while (cursor < end && *cursor >= '0' && *cursor <= '9') {
			unsigned digit = *cursor++ - '0';
			if (fields[i] > (UINT64_MAX - digit) / 10)
				return NULL;
			fields[i] = fields[i] * 10 + digit;
			digits++;
		}
		if (!digits || cursor == end || *cursor++ != ':')
			return NULL;
	}
	if (fields[0] > INT64_MAX || fields[1] > INT64_MAX - fields[0] ||
	    validate_src_path(cursor, end - cursor))
		return NULL;
	CALLOC_ARRAY(source, 1);
	source->offset = fields[0];
	source->length = fields[1];
	source->path = xmemdupz(cursor, end - cursor);
	return source;
}

/*
 * Parse a pkt-line v1 executor response.
 *
 * Preflight success (one ordered disposition per request item):
 *   <pkt> status=ok
 *   <delim>
 *   <pkt> disposition=projected|materialize
 *   ...
 *   <flush>
 *
 * Materialize format (item_key = "source"; ranges of one source spool):
 *   <pkt> status=ok
 *   <delim>
 *   <pkt> source=<offset>:<length>:<abs_path>
 *   <delim>
 *   <pkt> source=<offset>:<length>:<abs_path>
 *   ...
 *   <flush>
 *
 * Checkin format (item_key = "pointer"; bytes are inline hex):
 *   <pkt> status=ok
 *   <delim>
 *   <pkt> pointer=<hex>
 *   <pkt> fence_oid=<sha256> (optional)
 *   ...
 *   <flush>
 *
 *   OR (status != ok):
 *   <pkt> status=rejected|error
 *   <pkt> message=<text>
 *   <flush>
 *
 * A successful preflight fills batch item dispositions; other batches fill
 * item_values_out. Each item section contains exactly one value. Failed replies
 * have only status + required message, with no item sections.
 *
 * Key order within a section is independent.  Unknown keys, duplicate
 * keys (within a section), and trailing data after flush are rejected.
 * Control characters (< 0x20, except TAB) in values are rejected.
 *
 * Returns 0 on success, -1 on parse error.
 */
static int parse_executor_response(const char *buf, size_t len,
				   struct strbuf *status_out,
				   struct strbuf *msg_out,
				   struct string_list *item_values_out,
				   const char *item_key,
				   struct string_list *fence_oids_out,
				   struct textil_ext_takeover_batch *preflight_batch)
{
	size_t pos = 0;
	int has_status = 0, has_message = 0;
	int in_item_section = 0;
	int has_item_value = 0;
	int has_fence_oid = 0;
	int disposition_nr = 0;
	int section_has_value = 0;

	for (;;) {
		const char *line;
		size_t line_len;
		enum pktline_mem_status st;
		const char *eq;
		size_t key_len, val_len;
		const char *val;
		size_t k;

		st = pktline_read_mem(buf, len, &pos, &line, &line_len);

		if (st == PKTLINE_MEM_ERROR)
			return -1;
		if (st == PKTLINE_MEM_FLUSH) {
			if (in_item_section &&
			    !(preflight_batch ? section_has_value : has_item_value))
				return -1;
			break;
		}
		if (st == PKTLINE_MEM_DELIM) {
			/* Item sections require a successful batch reply. */
			if ((!item_values_out && !preflight_batch) || !has_status)
				return -1;
			if (in_item_section &&
			    !(preflight_batch ? section_has_value : has_item_value))
				return -1;
			if (strcmp(status_out->buf, "ok"))
				return -1; /* delim not allowed for non-ok */
			has_item_value = 0;
			has_fence_oid = 0;
			section_has_value = 0;
			in_item_section = 1;
			continue;
		}

		/* PKTLINE_MEM_DATA: parse key=value */
		eq = memchr(line, '=', line_len);
		if (!eq)
			return -1;

		key_len = (size_t)(eq - line);
		val = eq + 1;
		val_len = line_len - key_len - 1;

		/* Reject control characters (< 0x20) in value, except TAB */
		for (k = 0; k < val_len; k++) {
			if ((unsigned char)val[k] < 0x20 && val[k] != '\t')
				return -1;
		}

		if (in_item_section) {
			if (preflight_batch) {
				int projected;
				if (section_has_value)
					return -1;
				section_has_value = 1;
				if (key_len != 11 || memcmp(line, "disposition", 11))
					return -1;
				if (val_len == 9 && !memcmp(val, "projected", 9))
					projected = 1;
				else if (val_len == 11 && !memcmp(val, "materialize", 11))
					projected = 0;
				else if (val_len == 11 && !memcmp(val, "placeholder", 11))
					projected = 2;
				else
					return -1;
				if (disposition_nr >= preflight_batch->nr_items)
					return -1;
				preflight_batch->items[disposition_nr++].projected = projected;
				continue;
			}
			if (key_len == strlen(item_key) &&
			    !memcmp(line, item_key, key_len)) {
				struct strbuf value_buf = STRBUF_INIT;
				if (has_item_value)
					return -1;
				if (!strcmp(item_key, "source")) {
					struct textil_ext_source *source = parse_source(val, val_len);
					struct string_list_item *item;
					if (!source)
						return -1;
					item = string_list_append_nodup(item_values_out, source->path);
					item->util = source;
				} else {
					if (validate_pointer_hex(val, val_len))
						return -1;
					strbuf_add(&value_buf, val, val_len);
					string_list_append(item_values_out, value_buf.buf);
				}
				has_item_value = 1;
				strbuf_release(&value_buf);
			} else if (fence_oids_out && key_len == 9 &&
				   !memcmp(line, "fence_oid", 9)) {
				struct strbuf oid_buf = STRBUF_INIT;
				/* A sealed object's SHA-256 LFS OID, at most one per item. */
				if (has_fence_oid || val_len != 64)
					return -1;
				for (k = 0; k < val_len; k++)
					if (!isxdigit((unsigned char)val[k]))
						return -1;
				strbuf_add(&oid_buf, val, val_len);
				string_list_append(fence_oids_out, oid_buf.buf);
				has_fence_oid = 1;
				strbuf_release(&oid_buf);
			} else {
				return -1; /* unknown key in item section */
			}
		} else if (key_len == 6 && !memcmp(line, "status", 6)) {
			if (has_status)
				return -1; /* duplicate */
			strbuf_add(status_out, val, val_len);
			has_status = 1;
		} else if (key_len == 7 && !memcmp(line, "message", 7)) {
			if (has_message)
				return -1; /* duplicate */
			if (val_len > TEXTIL_EXT_MAX_MESSAGE_LEN)
				return -1;
			strbuf_add(msg_out, val, val_len);
			has_message = 1;
		} else {
			return -1; /* unknown key */
		}
	}

	if (preflight_batch && in_item_section && !section_has_value)
		return -1;
	if (preflight_batch && !strcmp(status_out->buf, "ok") &&
	    (disposition_nr != preflight_batch->nr_items || has_message))
		return -1;

	/* Reject trailing data after flush */
	if (pos < len)
		return -1;

	/* status is always required */
	if (!has_status)
		return -1;

	/* Validate status value */
	if (strcmp(status_out->buf, "ok") &&
	    strcmp(status_out->buf, "rejected") &&
	    strcmp(status_out->buf, "error"))
		return -1;

	/* message is required when status != ok */
	if (strcmp(status_out->buf, "ok") && !has_message)
		return -1;

	/* Item values are forbidden when status != ok. */
	if (item_values_out && item_values_out->nr > 0 &&
	    strcmp(status_out->buf, "ok"))
		return -1;

	/* A successful value batch requires at least one item. */
	if (item_values_out && !strcmp(status_out->buf, "ok") &&
	    item_values_out->nr == 0)
		return -1;

	/* A successful value batch forbids message. */
	if (item_values_out && !strcmp(status_out->buf, "ok") && has_message)
		return -1;

	return 0;
}

static enum textil_ext_executor_status execute_item_value_slice(
	const struct textil_ext_takeover_batch *batch,
	const struct strbuf *request,
	const char *count_mismatch_label,
	struct string_list *item_values_out,
	const char *item_key,
	struct string_list *fence_oids_out,
	struct strbuf *err)
{
#ifndef SUPPORTS_SIMPLE_IPC
	strbuf_addstr(err,
		_("textil-ext: simple-ipc not available on this platform"));
	return TEXTIL_EXT_EXECUTOR_ERROR;
#else
	const char *endpoint;
	struct strbuf answer = STRBUF_INIT;
	struct strbuf status_str = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct ipc_client_connect_options options
		= IPC_CLIENT_CONNECT_OPTIONS_INIT;
	enum textil_ext_executor_status ipc_status;
	enum textil_ext_executor_status status;
	uint64_t trace_start_ns = (uint64_t)getnanotime();

	endpoint = endpoint_from_env(err);
	if (!endpoint) {
		status = TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET;
		goto done;
	}

	options.wait_if_busy = 1;
	options.wait_if_not_found = 0;

	ipc_status = send_controller_request(batch, endpoint, &options,
					    request, &answer);
	if (ipc_status != TEXTIL_EXT_EXECUTOR_OK) {
		strbuf_addf(err,
			ipc_status == TEXTIL_EXT_EXECUTOR_CONNECT_FAILED ?
			_("textil-ext: failed to connect to endpoint '%s'") :
			_("textil-ext: failed to exchange request with endpoint '%s'"),
			endpoint);
		status = ipc_status;
		goto done;
	}

	if (parse_executor_response(answer.buf, answer.len,
				    &status_str, &msg,
				    item_values_out, item_key, fence_oids_out, NULL)) {
		strbuf_addf(err,
			_("textil-ext: invalid response from endpoint '%s'"),
			endpoint);
		status = TEXTIL_EXT_EXECUTOR_INVALID;
		goto done;
	}

	if (!strcmp(status_str.buf, "ok")) {
		if (item_values_out->nr != batch->nr_items) {
			strbuf_addf(err,
				_("textil-ext: %s %s count mismatch: got %lu, expected %d"),
				count_mismatch_label, item_key,
				(unsigned long)item_values_out->nr,
				batch->nr_items);
			status = TEXTIL_EXT_EXECUTOR_INVALID;
			goto done;
		}
		status = TEXTIL_EXT_EXECUTOR_OK;
		goto done;
	}

	if (!strcmp(status_str.buf, "rejected")) {
		strbuf_addf(err,
			_("textil-ext: takeover rejected: %s"),
			msg.len ? msg.buf : "(no message)");
		status = TEXTIL_EXT_EXECUTOR_REJECTED;
	} else {
		strbuf_addf(err,
			_("textil-ext: takeover error: %s"),
			msg.len ? msg.buf : "(no message)");
		status = TEXTIL_EXT_EXECUTOR_ERROR;
	}

done:
	trace_batch_roundtrip(batch, endpoint, status, err->buf, trace_start_ns);
	strbuf_release(&answer);
	strbuf_release(&status_str);
	strbuf_release(&msg);
	return status;
#endif /* SUPPORTS_SIMPLE_IPC */
}

static enum textil_ext_executor_status execute_item_value_batch(
	const struct textil_ext_takeover_batch *batch,
	const char *count_mismatch_label,
	struct string_list *item_values_out,
	const char *item_key,
	struct string_list *fence_oids_out,
	struct strbuf *err)
{
	struct strbuf request = STRBUF_INIT;
	struct string_list values = STRING_LIST_INIT_DUP;
	struct string_list oids = STRING_LIST_INIT_DUP;
	struct textil_ext_takeover_batch slice = *batch;
	enum textil_ext_executor_status status = TEXTIL_EXT_EXECUTOR_ERROR;
	int start = 0;
	size_t i;

	while (start < batch->nr_items) {
		strbuf_reset(&request);
		if (build_batch_request(batch, start, &request, &slice.nr_items, err)) {
			status = TEXTIL_EXT_EXECUTOR_ERROR;
			goto done;
		}
		slice.items = batch->items + start;
		{
			struct string_list slice_values = STRING_LIST_INIT_DUP;
			struct string_list slice_oids = STRING_LIST_INIT_DUP;

			status = execute_item_value_slice(&slice, &request,
				count_mismatch_label, &slice_values, item_key,
				fence_oids_out ? &slice_oids : NULL, err);
			if (status == TEXTIL_EXT_EXECUTOR_OK) {
				for (i = 0; i < slice_values.nr; i++) {
					struct string_list_item *item = string_list_append_nodup(&values, slice_values.items[i].string);
					item->util = slice_values.items[i].util;
					slice_values.items[i].string = NULL;
					slice_values.items[i].util = NULL;
				}
				for (i = 0; i < slice_oids.nr; i++) {
					string_list_append_nodup(&oids, slice_oids.items[i].string);
					slice_oids.items[i].string = NULL;
				}
			}
			string_list_clear(&slice_values, 1);
			string_list_clear(&slice_oids, 0);
		}
		if (status != TEXTIL_EXT_EXECUTOR_OK)
			goto done;
		start += slice.nr_items;
	}

	/* Publish ordered results only after every slice has succeeded. */
	for (i = 0; i < values.nr; i++) {
		struct string_list_item *item = string_list_append_nodup(item_values_out, values.items[i].string);
		item->util = values.items[i].util;
		values.items[i].string = NULL;
		values.items[i].util = NULL;
	}
	if (fence_oids_out)
		for (i = 0; i < oids.nr; i++) {
			string_list_append_nodup(fence_oids_out, oids.items[i].string);
			oids.items[i].string = NULL;
		}
done:
	strbuf_release(&request);
	string_list_clear(&values, 1);
	string_list_clear(&oids, 0);
	return status;
}

/* --- Preflight collection ----------------------------------------------- */

#define TEXTIL_EXT_MAX_POINTER_BLOB_SIZE 8192
/* Keep in sync with textil-source-pointer's MAX_SOURCE_POINTER_BYTES. */
#define TEXTIL_EXT_MAX_SOURCE_POINTER_BLOB_SIZE 1024

static const char lfs_pointer_version[] = "https://git-lfs.github.com/spec/v1";

static int is_ascii_hex_n(const char *s, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return 0;
	}
	return 1;
}

static void trim_ascii_space(const char **start, size_t *len)
{
	while (*len && isspace(**start)) {
		(*start)++;
		(*len)--;
	}
	while (*len && isspace((*start)[*len - 1]))
		(*len)--;
}

/*
 * The pointer grammar of the Textil clean conversion, without extensions:
 * LF or CRLF lines, the version first, and every field exactly once. Keep in
 * sync with textil-git-filter's StandardLfsPointer::from_clean_input().
 */
static int blob_content_is_lfs_pointer(const char *buf, size_t len,
				       uint64_t *size_out)
{
	const char *p = buf;
	const char *end = buf + len;
	int has_version = 0, has_oid = 0, has_size = 0;
	uint64_t size = 0;

	while (p < end) {
		const char *line_end = memchr(p, '\n', end - p);
		const char *next = line_end ? line_end + 1 : end;
		const char *value = p;
		size_t line_len = (line_end ? line_end : end) - p;

		if (line_end && line_len && p[line_len - 1] == '\r')
			line_len--;

		if (skip_prefix_mem(p, line_len, "version ", &value, &line_len)) {
			if (has_version++ ||
			    !skip_prefix_mem(value, line_len, lfs_pointer_version,
					     &value, &line_len) ||
			    line_len)
				return 0;
		} else if (!has_version) {
			return 0;
		} else if (skip_prefix_mem(p, line_len, "oid sha256:", &value, &line_len)) {
			trim_ascii_space(&value, &line_len);
			if (has_oid++ || line_len != 64 ||
			    !is_ascii_hex_n(value, line_len))
				return 0;
		} else if (skip_prefix_mem(p, line_len, "size ", &value, &line_len)) {
			trim_ascii_space(&value, &line_len);
			if (has_size++ || !line_len)
				return 0;
			for (; line_len; value++, line_len--) {
				if (!isdigit(*value) ||
				    unsigned_mult_overflows(size, (uint64_t)10) ||
				    unsigned_add_overflows(size * 10, (uint64_t)(*value - '0')))
					return 0;
				size = size * 10 + (*value - '0');
			}
		} else if (line_len) {
			return 0;
		}

		p = next;
	}

	if (!has_version || !has_oid || !has_size)
		return 0;
	if (size_out)
		*size_out = size;
	return 1;
}

static char *pointer_to_hex(const char *pointer, size_t size)
{
	char *hex = xmallocz(size * 2);
	size_t i;

	for (i = 0; i < size; i++) {
		hex[2 * i] = "0123456789abcdef"[((unsigned char)pointer[i]) >> 4];
		hex[2 * i + 1] = "0123456789abcdef"[((unsigned char)pointer[i]) & 15];
	}
	return hex;
}

static int blob_oid_is_pointer(
	const struct object_id *oid,
	const char *source_prefix,
	int *is_pointer, char **pointer_hex,
	struct strbuf *err)
{
	enum object_type type;
	size_t size;
	void *blob;

	if (!oid || !is_pointer || !err)
		BUG("textil_ext_blob_oid_is_lfs_pointer called with NULL argument");

	blob = odb_read_object(the_repository->objects, oid, &type, &size);
	if (!blob) {
		strbuf_addf(err,
			    _("textil-ext: failed to read blob '%s'"),
			    oid_to_hex(oid));
		return -1;
	}
	if (type != OBJ_BLOB) {
		free(blob);
		strbuf_addf(err,
			    _("textil-ext: object '%s' is not a blob"),
			    oid_to_hex(oid));
		return -1;
	}

	if (size > (source_prefix ? TEXTIL_EXT_MAX_SOURCE_POINTER_BLOB_SIZE :
				   TEXTIL_EXT_MAX_POINTER_BLOB_SIZE)) {
		free(blob);
		*is_pointer = 0;
		return 0;
	}

	*is_pointer = source_prefix ?
		starts_with(blob, source_prefix) :
		blob_content_is_lfs_pointer(blob, size, NULL);
	if (*is_pointer && pointer_hex)
		*pointer_hex = pointer_to_hex(blob, size);
	free(blob);
	return 0;
}

int textil_ext_blob_oid_is_lfs_pointer(
	const struct object_id *oid,
	int *is_pointer,
	struct strbuf *err)
{
	return blob_oid_is_pointer(oid, NULL, is_pointer, NULL, err);
}

int textil_ext_lfs_size_differs(
	struct index_state *istate,
	const char *path,
	const struct object_id *oid,
	off_t file_size)
{
	const unsigned flags = OBJECT_INFO_SKIP_FETCH_OBJECT | OBJECT_INFO_QUICK;
	struct object_database *odb = istate->repo->objects;
	struct object_info oi = OBJECT_INFO_INIT;
	struct textil_ext_eval_result eval;
	struct conv_attrs ca;
	const char *filter_name;
	uint64_t pointer_size;
	size_t blob_size;
	void *blob;
	int is_pointer;

	if (!textil_ext_policy_is_active() ||
	    file_size <= TEXTIL_EXT_MAX_POINTER_BLOB_SIZE)
		return 0;

	convert_attrs(istate, &ca, path);
	filter_name = conv_attrs_filter_name(&ca);
	if (!filter_name || strcmp(filter_name, "lfs") ||
	    !textil_ext_identity_conversion(&ca))
		return 0;
	textil_ext_evaluate_for_checkin(filter_name, 1, &eval);
	if (!eval.matched || eval.action != TEXTIL_ACTION_TAKEOVER)
		return 0;

	/* A path that only recently became LFS may still index a large asset. */
	oi.sizep = &blob_size;
	if (odb_read_object_info_extended(odb, oid, &oi, flags) ||
	    blob_size > TEXTIL_EXT_MAX_POINTER_BLOB_SIZE)
		return 0;
	oi.contentp = &blob;
	if (odb_read_object_info_extended(odb, oid, &oi, flags))
		return 0;

	is_pointer = blob_content_is_lfs_pointer(blob, blob_size, &pointer_size);
	free(blob);
	return is_pointer && pointer_size != (uint64_t)file_size;
}

static int blob_oid_is_takeover_candidate(
	const struct object_id *oid,
	const char *filter_name,
	enum textil_ext_executor_phase phase,
	int *is_pointer, char **pointer_hex,
	struct strbuf *err)
{
	const char *source_prefix;

	*is_pointer = 0;
	if (!filter_name)
		return 0;
	if (!strcmp(filter_name, "lfs"))
		return blob_oid_is_pointer(oid, NULL, is_pointer, pointer_hex, err);
	if (phase != TEXTIL_EXT_EXEC_PHASE_PREFLIGHT)
		return 0;
	if (!strcmp(filter_name, "p4"))
		source_prefix = "version https://textil.dev/spec/perforce-pointer/";
	else if (!strcmp(filter_name, "svn"))
		source_prefix = "version https://textil.dev/spec/subversion-pointer/";
	else
		return 0;

	/* Rust textil-source-pointer owns validation; only select candidates. */
	return blob_oid_is_pointer(oid, source_prefix, is_pointer, pointer_hex, err);
}

static void textil_ext_collect_takeover_batch(
	struct index_state *index,
	const char *operation,
	const char *repo_root,
	enum textil_ext_executor_phase phase,
	struct textil_ext_takeover_batch *batch_out)
{
	int i;
	int alloc = 0;

	memset(batch_out, 0, sizeof(*batch_out));
	batch_out->phase = phase;
	batch_out->operation = operation;
	batch_out->repo_root = repo_root;

	for (i = 0; i < index->cache_nr; i++) {
		struct cache_entry *ce = index->cache[i];
		struct conv_attrs ca;
		struct textil_ext_eval_result ext_result;
		const char *filter_name;
		struct textil_ext_takeover_item *item;
		struct strbuf pointer_err = STRBUF_INIT;
		int is_pointer = 0;
		char *pointer_hex = NULL;

		if (!(ce->ce_flags & CE_UPDATE))
			continue;
		if (!S_ISREG(ce->ce_mode))
			continue;

		convert_attrs(index, &ca, ce->name);
		filter_name = conv_attrs_filter_name(&ca);
		if (!textil_ext_identity_conversion(&ca))
			continue; /* Git owns EOL/ident/encoding and custom filter chains. */
		if (phase == TEXTIL_EXT_EXEC_PHASE_MATERIALIZE &&
		    textil_ext_placeholder_cache_lookup(ce->name, oid_to_hex(&ce->oid)))
			continue;
		if (phase == TEXTIL_EXT_EXEC_PHASE_PREFLIGHT)
			textil_ext_evaluate_for_preflight(
				filter_name, 1, &ext_result);
		else if (phase == TEXTIL_EXT_EXEC_PHASE_MATERIALIZE)
			textil_ext_evaluate_for_checkout(
				filter_name, 1, &ext_result);
		else
			BUG("unsupported checkout batch collection phase: %d",
			    phase);

		if (!ext_result.matched ||
		    ext_result.action != TEXTIL_ACTION_TAKEOVER)
			continue;

		if (blob_oid_is_takeover_candidate(&ce->oid, filter_name, phase,
						  &is_pointer, &pointer_hex, &pointer_err))
			die("%s", pointer_err.buf);
		strbuf_release(&pointer_err);
		if (!is_pointer)
			continue;

		ALLOC_GROW(batch_out->items,
			   batch_out->nr_items + 1, alloc);
		item = &batch_out->items[batch_out->nr_items++];
		memset(item, 0, sizeof(*item));
		item->path = xstrdup(ce->name);
		item->rule_id = ext_result.rule_id;
		item->attr_filter = filter_name ?
			xstrdup(filter_name) : NULL;
		item->blob_oid = xstrdup(oid_to_hex(&ce->oid));
		item->pointer_hex = pointer_hex;
		item->is_regular_file = 1;
		item->strict = ext_result.strict;
		item->capabilities = ext_result.capabilities;
		item->nr_capabilities = ext_result.nr_capabilities;
		item->checkout_entry = ce;
	}
}

int textil_ext_collect_preflight_takeover_batch(
	struct index_state *index,
	const struct unpack_trees_options *options,
	const char *operation,
	const char *repo_root,
	struct textil_ext_takeover_batch *batch_out,
	struct strbuf *err)
{
	int i;
	struct index_state *source_index = options->src_index;
	int two_tree = options->merge && options->fn == twoway_merge &&
		options->internal.merge_size == 2;
	int overwrite = options->reset != UNPACK_RESET_NONE;
	struct strbuf absence_path = STRBUF_INIT;

	textil_ext_collect_takeover_batch(index, operation, repo_root,
					  TEXTIL_EXT_EXEC_PHASE_PREFLIGHT,
					  batch_out);
	for (i = 0; i < batch_out->nr_items; i++) {
		struct textil_ext_takeover_item *item = &batch_out->items[i];
		int pos = index_name_pos(source_index, item->path, strlen(item->path));

		item->checkout_admission = TEXTIL_EXT_CHECKOUT_MATERIALIZE;
		if (pos >= 0 && !ce_stage(source_index->cache[pos])) {
			const struct cache_entry *old = source_index->cache[pos];

			item->old_blob_oid = xstrdup(oid_to_hex(&old->oid));
			if (two_tree && !overwrite &&
			    S_ISREG(old->ce_mode) && !(old->ce_flags & CE_CONFLICTED) &&
			    !(!options->skip_sparse_checkout && ce_skip_worktree(old) &&
			      (old->ce_flags & CE_NEW_SKIP_WORKTREE)))
				item->checkout_admission = TEXTIL_EXT_CHECKOUT_VERIFIED_TWO_TREE;
		} else if (pos < 0) {
			int next = -pos - 1;
			int absent = item->checkout_entry->textil_worktree_absent;

			if (two_tree && !overwrite && absent) {
				item->checkout_admission = TEXTIL_EXT_CHECKOUT_VERIFIED_TWO_TREE;
				continue;
			}
			/* A stage-only entry is still an indexed predecessor. */
			if (!options->initial_checkout || !options->update ||
			    options->index_only ||
			    (next < source_index->cache_nr &&
			     !strcmp(source_index->cache[next]->name, item->path)))
				continue;
			/*
			 * Forced initial checkout skipped verify_absent(). Probe
			 * only these selected takeover targets, before any mutation.
			 */
			if (!absent && options->reset == UNPACK_RESET_OVERWRITE_UNTRACKED)
				absent = textil_verify_initial_checkout_absence(
					item->checkout_entry, &absence_path, err);
			if (absent < 0) {
				strbuf_release(&absence_path);
				return -1;
			}
			if (absent)
				item->checkout_admission =
					TEXTIL_EXT_CHECKOUT_VERIFIED_INITIAL_ABSENCE;
		}
	}
	strbuf_release(&absence_path);
	return 0;
}

void textil_ext_collect_materialize_takeover_batch(
	struct index_state *index,
	const char *operation,
	const char *repo_root,
	struct textil_ext_takeover_batch *batch_out)
{
	textil_ext_collect_takeover_batch(index, operation, repo_root,
					  TEXTIL_EXT_EXEC_PHASE_MATERIALIZE,
					  batch_out);
}

/* --- Executor ----------------------------------------------------------- */

static enum textil_ext_executor_status execute_preflight_slice(
	struct textil_ext_takeover_batch *batch,
	const struct strbuf *request,
	struct strbuf *err)
{
	/* Preconditions (common, evaluated before #ifdef split) */
	if (!batch || !batch->items || batch->nr_items <= 0)
		BUG("execute_takeover_batch called with invalid batch");
	if (batch->phase != TEXTIL_EXT_EXEC_PHASE_PREFLIGHT &&
	    batch->phase != TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE)
		BUG("execute_takeover_batch called with non-preflight phase (phase=%d)",
		    batch->phase);
	if (!err)
		BUG("execute_takeover_batch called with NULL err");

#ifndef SUPPORTS_SIMPLE_IPC
	strbuf_addstr(err,
		_("textil-ext: simple-ipc not available on this platform"));
	return TEXTIL_EXT_EXECUTOR_ERROR;
#else
	const char *endpoint;
	struct strbuf answer = STRBUF_INIT;
	struct strbuf status_str = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct ipc_client_connect_options options
		= IPC_CLIENT_CONNECT_OPTIONS_INIT;
	enum textil_ext_executor_status ipc_status;
	enum textil_ext_executor_status status;
	uint64_t trace_start_ns = (uint64_t)getnanotime();

	/* 1. Resolve endpoint */
	endpoint = endpoint_from_env(err);
	if (!endpoint) {
		status = TEXTIL_EXT_EXECUTOR_ENDPOINT_UNSET;
		goto done;
	}

	/* 3. Send via simple-ipc */
	options.wait_if_busy = 1;
	options.wait_if_not_found = 0;

	ipc_status = send_controller_request(batch, endpoint, &options,
					    request, &answer);
	if (ipc_status != TEXTIL_EXT_EXECUTOR_OK) {
		strbuf_addf(err,
			ipc_status == TEXTIL_EXT_EXECUTOR_CONNECT_FAILED ?
			_("textil-ext: failed to connect to endpoint '%s'") :
			_("textil-ext: failed to exchange request with endpoint '%s'"),
			endpoint);
		status = ipc_status;
		goto done;
	}

	/* Validate the reply against this slice, not the complete operation. */
	if (parse_executor_response(answer.buf, answer.len,
				    &status_str, &msg, NULL, NULL, NULL, batch)) {
		strbuf_addf(err,
			_("textil-ext: invalid response from endpoint '%s'"),
			endpoint);
		status = TEXTIL_EXT_EXECUTOR_INVALID;
		goto done;
	}

	/* 6. Map status */
	if (!strcmp(status_str.buf, "ok")) {
		status = TEXTIL_EXT_EXECUTOR_OK;
		goto done;
	}

	if (!strcmp(status_str.buf, "rejected")) {
		strbuf_addf(err,
			_("textil-ext: takeover rejected: %s"),
			msg.len ? msg.buf : "(no message)");
		status = TEXTIL_EXT_EXECUTOR_REJECTED;
	} else {
		strbuf_addf(err,
			_("textil-ext: takeover error: %s"),
			msg.len ? msg.buf : "(no message)");
		status = TEXTIL_EXT_EXECUTOR_ERROR;
	}

done:
	trace_batch_roundtrip(batch, endpoint, status, err->buf, trace_start_ns);
	strbuf_release(&answer);
	strbuf_release(&status_str);
	strbuf_release(&msg);
	return status;
#endif /* SUPPORTS_SIMPLE_IPC */
}

enum textil_ext_executor_status textil_ext_execute_takeover_batch(
	struct textil_ext_takeover_batch *batch,
	struct strbuf *err)
{
	struct textil_ext_takeover_batch slice;
	struct strbuf request = STRBUF_INIT;
	enum textil_ext_executor_status status = TEXTIL_EXT_EXECUTOR_ERROR;
	int start = 0;

	if (!batch || !batch->items || batch->nr_items <= 0)
		BUG("execute_takeover_batch called with invalid batch");
	if (batch->phase != TEXTIL_EXT_EXEC_PHASE_PREFLIGHT &&
	    batch->phase != TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE)
		BUG("execute_takeover_batch called with non-preflight phase");
	if (!err)
		BUG("execute_takeover_batch called with NULL err");
	slice = *batch;
	while (start < batch->nr_items) {
		strbuf_reset(&request);
		if (build_batch_request(batch, start, &request, &slice.nr_items, err)) {
			status = TEXTIL_EXT_EXECUTOR_ERROR;
			break;
		}
		slice.items = batch->items + start;
		status = execute_preflight_slice(&slice, &request, err);
		if (status != TEXTIL_EXT_EXECUTOR_OK)
			break;
		if (batch->phase == TEXTIL_EXT_EXEC_PHASE_PREFLIGHT) {
			int i;
			for (i = 0; i < slice.nr_items; i++) {
				const struct textil_ext_takeover_item *item = &slice.items[i];
				if (item->projected == 2) {
					char *key = make_cache_key(item->path, item->blob_oid);
					strmap_put(&placeholder_cache, key, (void *)1);
					free(key);
				}
			}
		}
		start += slice.nr_items;
	}
	strbuf_release(&request);
	return status;
}

void textil_ext_materialize_batch_result_init(
	struct textil_ext_materialize_batch_result *result)
{
	if (!result)
		BUG("textil_ext_materialize_batch_result_init called with NULL result");

	memset(result, 0, sizeof(*result));
	string_list_init_dup(&result->sources);
}

void textil_ext_materialize_batch_result_release(
	struct textil_ext_materialize_batch_result *result)
{
	if (!result)
		return;

	string_list_clear(&result->sources, 1);
}

enum textil_ext_executor_status textil_ext_resolve_materialize_batch(
	const struct textil_ext_takeover_batch *batch,
	struct textil_ext_materialize_batch_result *result_out,
	struct strbuf *err)
{
	if (!batch || !batch->items || batch->nr_items <= 0)
		BUG("resolve_materialize_batch called with invalid batch");
	if (batch->phase != TEXTIL_EXT_EXEC_PHASE_MATERIALIZE)
		BUG("resolve_materialize_batch called with non-materialize phase");
	if (!result_out)
		BUG("resolve_materialize_batch called with NULL result_out");
	if (!err)
		BUG("resolve_materialize_batch called with NULL err");

	return execute_item_value_batch(batch, "materialize",
				      &result_out->sources, "source", NULL, err);
}


void textil_ext_resolve_worktree_root(struct strbuf *out)
{
	struct strbuf realdir = STRBUF_INIT;
	const char *worktree = repo_get_work_tree(the_repository);
	const char *last_slash;

	/*
	 * The controller request belongs to the Git process' active worktree.
	 * Textil projects deliberately keep the common Git directory at
	 * <project>/.bare and the primary worktree at <project>/default; deriving
	 * a path by stripping ".bare" therefore names a non-repository project
	 * container.  Linked worktrees have the same authority requirement.
	 */
	if (worktree && *worktree) {
		strbuf_realpath(out, worktree, 1);
		return;
	}

	/* Bare/no-worktree callers retain the common-dir parent fallback. */
	strbuf_realpath(&realdir, the_repository->commondir, 1);
	last_slash = strrchr(realdir.buf, '/');
	if (last_slash && last_slash > realdir.buf)
		strbuf_add(out, realdir.buf, last_slash - realdir.buf);
	else
		strbuf_addstr(out, realdir.buf);
	strbuf_release(&realdir);
}

void textil_ext_takeover_batch_release(struct textil_ext_takeover_batch *batch)
{
	int i;

	if (!batch || !batch->items)
		return;

	for (i = 0; i < batch->nr_items; i++) {
		free(batch->items[i].path);
		free(batch->items[i].attr_filter);
		free(batch->items[i].blob_oid);
		free(batch->items[i].pointer_hex);
		free(batch->items[i].old_blob_oid);
		free(batch->items[i].input_path);
	}
}

/* --- Materialize pre-resolution cache ----------------------------------- */

#include "strmap.h"

/*
 * Global cache: "path\toid" → completed source range.
 * Populated once before the sequential checkout loop, looked up per-file.
 */
static struct strmap materialize_cache = STRMAP_INIT;
static struct strmap source_handles = STRMAP_INIT;

int textil_ext_copy_source_to_fd(const struct textil_ext_source *source, int out_fd)
{
	int *fd = strmap_get(&source_handles, source->path);
	uint64_t offset = source->offset, remaining = source->length;
	char buffer[65536];
	if (!fd) {
		int opened = open(source->path, O_RDONLY);
		if (opened < 0)
			return error_errno("textil-ext: cannot open source spool '%s'", source->path);
		fd = xmalloc(sizeof(*fd));
		*fd = opened;
		strmap_put(&source_handles, source->path, fd);
	}
	while (remaining) {
		size_t count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
		ssize_t read = xpread(*fd, buffer, count, (off_t)offset);
		if (read <= 0) {
			if (!read)
				errno = EIO;
			return error_errno("textil-ext: cannot read completed source range");
		}
		if (write_in_full(out_fd, buffer, read) < 0)
			return error_errno("textil-ext: cannot write checkout output");
		offset += read;
		remaining -= read;
	}
	return 0;
}
static int materialize_cache_populated;

static char *make_cache_key(const char *path, const char *oid_hex)
{
	struct strbuf key = STRBUF_INIT;
	strbuf_addstr(&key, path);
	strbuf_addch(&key, '\t');
	strbuf_addstr(&key, oid_hex);
	return strbuf_detach(&key, NULL);
}

int textil_ext_preresolve_materialize_cache(
	const struct textil_ext_takeover_batch *preflight_batch,
	struct strbuf *err)
{
	struct textil_ext_takeover_batch mat_batch;
	struct textil_ext_takeover_item *items;
	struct textil_ext_materialize_batch_result result;
	struct strbuf main_wt = STRBUF_INIT;
	enum textil_ext_executor_status status;
	int i;

	if (materialize_cache_populated)
		return 0;
	if (!preflight_batch || preflight_batch->nr_items <= 0)
		return 0;

	/* materialize batch を preflight batch と同じ候補で構築する */
	CALLOC_ARRAY(items, preflight_batch->nr_items);
	for (i = 0; i < preflight_batch->nr_items; i++) {
		const struct textil_ext_takeover_item *src = &preflight_batch->items[i];
		items[i].path = xstrdup(src->path);
		items[i].rule_id = src->rule_id;
		items[i].attr_filter = src->attr_filter ? xstrdup(src->attr_filter) : NULL;
		items[i].blob_oid = src->blob_oid ? xstrdup(src->blob_oid) : NULL;
		items[i].pointer_hex = src->pointer_hex ? xstrdup(src->pointer_hex) : NULL;
		items[i].is_regular_file = src->is_regular_file;
		items[i].strict = src->strict;
		items[i].capabilities = src->capabilities;
		items[i].nr_capabilities = src->nr_capabilities;
	}

	textil_ext_resolve_worktree_root(&main_wt);
	memset(&mat_batch, 0, sizeof(mat_batch));
	mat_batch.phase = TEXTIL_EXT_EXEC_PHASE_MATERIALIZE;
	mat_batch.operation = "checkout";
	mat_batch.repo_root = main_wt.buf;
	mat_batch.items = items;
	mat_batch.nr_items = preflight_batch->nr_items;

	textil_ext_materialize_batch_result_init(&result);
	status = textil_ext_resolve_materialize_batch(&mat_batch, &result, err);

	if (status != TEXTIL_EXT_EXECUTOR_OK) {
		textil_ext_materialize_batch_result_release(&result);
		strbuf_release(&main_wt);
		textil_ext_takeover_batch_release(&mat_batch);
		free(items);
		return -1;
	}

	if (result.sources.nr != preflight_batch->nr_items)
		BUG("preresolve: batch returned %lu sources for %d items",
		    (unsigned long)result.sources.nr, preflight_batch->nr_items);

	/* cache にストアする */
	for (i = 0; i < preflight_batch->nr_items; i++) {
		char *key = make_cache_key(
			preflight_batch->items[i].path,
			preflight_batch->items[i].blob_oid);
		strmap_put(&materialize_cache, key, result.sources.items[i].util);
		result.sources.items[i].string = NULL;
		result.sources.items[i].util = NULL;
		free(key);
	}
	materialize_cache_populated = 1;

	textil_ext_materialize_batch_result_release(&result);
	strbuf_release(&main_wt);
	textil_ext_takeover_batch_release(&mat_batch);
	free(items);
	return 0;
}

const struct textil_ext_source *textil_ext_materialize_cache_lookup(
	const char *path, const char *blob_oid_hex)
{
	char *key;
	const struct textil_ext_source *source;

	if (!materialize_cache_populated)
		return NULL;
	key = make_cache_key(path, blob_oid_hex);
	source = strmap_get(&materialize_cache, key);
	free(key);
	return source;
}

void textil_ext_materialize_cache_clear(void)
{
	struct hashmap_iter iter;
	struct strmap_entry *entry;

	hashmap_for_each_entry(&materialize_cache.map, &iter, entry, ent) {
		struct textil_ext_source *source = entry->value;
		free(source->path);
		free(source);
	}
	hashmap_for_each_entry(&source_handles.map, &iter, entry, ent) {
		int *fd = entry->value;
		close(*fd);
		free(fd);
	}
	strmap_clear(&source_handles, 0);
	strmap_clear(&materialize_cache, 0);
	materialize_cache_populated = 0;
	strmap_clear(&placeholder_cache, 0);
}

/* --- Materialize one-to-fd helper --------------------------------------- */

int textil_ext_materialize_one_to_fd(
	const char *ce_name,
	const struct object_id *ce_oid,
	const char *attr_filter,
	const struct textil_ext_eval_result *eval_result,
	const char *repo_root,
	int out_fd,
	struct strbuf *err)
{
	struct textil_ext_takeover_batch batch;
	struct textil_ext_takeover_item item;
	struct textil_ext_materialize_batch_result result;
	enum textil_ext_executor_status st;
	int ret = -1;

	memset(&batch, 0, sizeof(batch));
	memset(&item, 0, sizeof(item));
	textil_ext_materialize_batch_result_init(&result);

	item.path = xstrdup(ce_name);
	item.rule_id = eval_result->rule_id;
	item.attr_filter = attr_filter ? xstrdup(attr_filter) : NULL;
	item.blob_oid = xstrdup(oid_to_hex(ce_oid));
	{
		int is_pointer;
		if (blob_oid_is_pointer(ce_oid, NULL, &is_pointer, &item.pointer_hex, err))
			goto cleanup;
	}
	item.is_regular_file = 1;
	item.strict = eval_result->strict;
	item.capabilities = eval_result->capabilities;
	item.nr_capabilities = eval_result->nr_capabilities;

	batch.phase = TEXTIL_EXT_EXEC_PHASE_MATERIALIZE;
	batch.operation = "checkout";
	batch.repo_root = repo_root;
	batch.items = &item;
	batch.nr_items = 1;

	st = textil_ext_resolve_materialize_batch(&batch, &result, err);
	if (st != TEXTIL_EXT_EXECUTOR_OK) {
		error("textil-ext: materialize failed for '%s': %s",
		      ce_name, err->buf);
		goto cleanup;
	}

	ret = textil_ext_copy_source_to_fd(result.sources.items[0].util, out_fd);

cleanup:
	textil_ext_takeover_batch_release(&batch);
	textil_ext_materialize_batch_result_release(&result);
	return ret;
}

int textil_ext_add_materialize_buffer(
	struct textil_ext_takeover_batch *batch,
	int *alloc,
	struct index_state *istate,
	const char *path,
	const char *buf,
	size_t size)
{
	struct conv_attrs ca;
	struct textil_ext_eval_result eval_result;
	struct textil_ext_takeover_item *item;
	struct object_id oid;
	const char *attr_filter;

	if (size > TEXTIL_EXT_MAX_POINTER_BLOB_SIZE ||
	    !blob_content_is_lfs_pointer(buf, size, NULL))
		return 0;
	convert_attrs(istate, &ca, path);
	attr_filter = conv_attrs_filter_name(&ca);
	textil_ext_evaluate_for_checkout(attr_filter, 1, &eval_result);
	if (!eval_result.matched ||
	    eval_result.action != TEXTIL_ACTION_TAKEOVER ||
	    !textil_ext_identity_conversion(&ca))
		return 0;

	hash_object_file(the_repository->hash_algo, buf, size, OBJ_BLOB, &oid);
	ALLOC_GROW(batch->items, batch->nr_items + 1, *alloc);
	item = &batch->items[batch->nr_items++];
	memset(item, 0, sizeof(*item));
	item->path = xstrdup(path);
	item->rule_id = eval_result.rule_id;
	item->attr_filter = xstrdup_or_null(attr_filter);
	item->blob_oid = xstrdup(oid_to_hex(&oid));
	item->pointer_hex = pointer_to_hex(buf, size);
	item->is_regular_file = 1;
	item->strict = eval_result.strict;
	item->capabilities = eval_result.capabilities;
	item->nr_capabilities = eval_result.nr_capabilities;
	return 1;
}

/* --- Checkin convert executor ------------------------------------------- */

enum textil_ext_executor_status textil_ext_execute_checkin_convert_batch(
	const struct textil_ext_takeover_batch *batch,
	struct string_list *pointers_out,
	struct string_list *fence_oids_out,
	struct strbuf *err)
{
	/* Preconditions (common, evaluated before #ifdef split) */
	if (!batch || !batch->items || batch->nr_items <= 0)
		BUG("execute_checkin_convert_batch called with invalid batch");
	if (batch->phase != TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT)
		BUG("execute_checkin_convert_batch called with non-checkin_convert phase");
	if (!pointers_out)
		BUG("execute_checkin_convert_batch called with NULL pointers_out");
	if (!err)
		BUG("execute_checkin_convert_batch called with NULL err");

	return execute_item_value_batch(batch, "checkin_convert",
				      pointers_out, "pointer", fence_oids_out, err);
}

/* --- Deferred checkin durability ---------------------------------------- */

/*
 * OIDs sealed by deferred conversions in this process. A fence request
 * carries about 77 bytes per OID. The count flush stays comfortably below
 * TEXTIL_EXT_MAX_REQUEST_BYTES; every fence still precedes the transaction
 * commit and so the index write.
 */
#define TEXTIL_EXT_FENCE_MAX_OIDS 65536

static struct strset pending_fence_oids = STRSET_INIT;

static int build_fence_request(struct strbuf *out, struct strbuf *err)
{
	const char *operation_id = getenv("TEXTIL_GIT_EXT_OPERATION_ID");
	const char *projection_workspace = getenv("TEXTIL_GIT_EXT_PROJECTION_WORKSPACE");
	struct strbuf repo_root = STRBUF_INIT;
	struct hashmap_iter iter;
	struct strmap_entry *entry;
	int ret = -1;

	textil_ext_resolve_worktree_root(&repo_root);
	if (validate_request_value("repo_root", repo_root.buf, err) ||
	    (operation_id &&
	     validate_request_value("operation_id", operation_id, err)) ||
	    (projection_workspace &&
	     validate_request_value("projection_workspace", projection_workspace, err)))
		goto done;

	packet_buf_write(out, "version=1\n");
	packet_buf_write(out, "command=durability_fence\n");
	packet_buf_write(out, "phase=checkin_convert\n");
	packet_buf_write(out, "operation=checkin\n");
	packet_buf_write(out, "repo_root=%s\n", repo_root.buf);
	if (operation_id)
		packet_buf_write(out, "operation_id=%s\n", operation_id);
	if (projection_workspace)
		packet_buf_write(out, "projection_workspace=%s\n", projection_workspace);
	strset_for_each_entry(&pending_fence_oids, &iter, entry) {
		packet_buf_delim(out);
		packet_buf_write(out, "oid=%s\n", entry->key);
	}
	packet_buf_flush(out);
	ret = 0;
done:
	strbuf_release(&repo_root);
	return ret;
}

int textil_ext_flush_deferred_durability(struct strbuf *err)
{
#ifndef SUPPORTS_SIMPLE_IPC
	if (!strset_get_size(&pending_fence_oids))
		return 0;
	strbuf_addstr(err,
		_("textil-ext: simple-ipc not available on this platform"));
	return -1;
#else
	struct textil_ext_takeover_batch trace_batch = {
		.phase = TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT,
		.operation = "durability_fence",
	};
	struct ipc_client_connect_options options
		= IPC_CLIENT_CONNECT_OPTIONS_INIT;
	struct strbuf request = STRBUF_INIT;
	struct strbuf answer = STRBUF_INIT;
	struct strbuf status_str = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	enum textil_ext_executor_status status = TEXTIL_EXT_EXECUTOR_ERROR;
	uint64_t trace_start_ns;
	const char *endpoint;

	if (!strset_get_size(&pending_fence_oids))
		return 0;
	trace_start_ns = (uint64_t)getnanotime();
	trace_batch.nr_items = strset_get_size(&pending_fence_oids);

	endpoint = endpoint_from_env(err);
	if (!endpoint || build_fence_request(&request, err))
		goto done;
	options.wait_if_busy = 1;
	options.wait_if_not_found = 0;
	if (send_controller_request(&trace_batch, endpoint, &options,
				    &request, &answer)) {
		strbuf_addf(err,
			_("textil-ext: failed to connect to endpoint '%s'"),
			endpoint);
		goto done;
	}
	if (parse_executor_response(answer.buf, answer.len, &status_str,
				    &msg, NULL, NULL, NULL, NULL)) {
		strbuf_addf(err,
			_("textil-ext: invalid response from endpoint '%s'"),
			endpoint);
		goto done;
	}
	if (strcmp(status_str.buf, "ok")) {
		strbuf_addf(err,
			_("textil-ext: durability fence failed: %s"),
			msg.len ? msg.buf : "(no message)");
		goto done;
	}
	status = TEXTIL_EXT_EXECUTOR_OK;
	strset_clear(&pending_fence_oids);
	strset_init(&pending_fence_oids);

done:
	trace_batch_roundtrip(&trace_batch, endpoint, status, err->buf,
			      trace_start_ns);
	strbuf_release(&request);
	strbuf_release(&answer);
	strbuf_release(&status_str);
	strbuf_release(&msg);
	return status == TEXTIL_EXT_EXECUTOR_OK ? 0 : -1;
#endif /* SUPPORTS_SIMPLE_IPC */
}

/*
 * Inside an open ODB transaction nothing can reference a converted
 * pointer before the transaction commits, so the durability fence moves
 * to that commit. Outside a transaction every conversion fences itself.
 */
static int checkin_durability_deferred(void)
{
	return the_repository->objects && the_repository->objects->transaction;
}

static int queue_deferred_fence(const struct string_list *fence_oids,
				struct strbuf *err)
{
	size_t i;

	for (i = 0; i < fence_oids->nr; i++)
		strset_add(&pending_fence_oids, fence_oids->items[i].string);
	if (strset_get_size(&pending_fence_oids) <
	    git_env_ulong("GIT_TEST_TEXTIL_EXT_FENCE_MAX_OIDS",
			  TEXTIL_EXT_FENCE_MAX_OIDS))
		return 0;
	return textil_ext_flush_deferred_durability(err);
}

/* Convert one item, queue its sealed OID if deferred, read the pointer. */
static enum textil_ext_executor_status run_single_checkin(struct textil_ext_takeover_batch *batch,
			      struct textil_ext_takeover_item *item,
			      const char *repo_root, const char *path,
			      struct strbuf *dst, struct strbuf *err)
{
	struct string_list pointers = STRING_LIST_INIT_DUP;
	struct string_list fence_oids = STRING_LIST_INIT_DUP;
	enum textil_ext_executor_status st;
	const char *hex;
	size_t len;
	enum textil_ext_executor_status ret = TEXTIL_EXT_EXECUTOR_ERROR;

	batch->phase = TEXTIL_EXT_EXEC_PHASE_CHECKIN_CONVERT;
	batch->operation = "checkin";
	batch->repo_root = repo_root;
	batch->items = item;
	batch->nr_items = 1;
	/* A conversion that stores nothing has nothing to fence. */
	batch->deferred_durability = !batch->hash_only && checkin_durability_deferred();

	st = textil_ext_execute_checkin_convert_batch(batch, &pointers,
						      &fence_oids, err);
	if (st != TEXTIL_EXT_EXECUTOR_OK) {
		ret = st;
		goto done;
	}
	if (fence_oids.nr && !batch->deferred_durability) {
		strbuf_addstr(err, _("textil-ext: fence_oid in an immediate checkin reply"));
		ret = TEXTIL_EXT_EXECUTOR_INVALID;
		error("textil-ext: checkin_convert failed for '%s': %s",
		      path, err->buf);
		goto done;
	}
	/* A fence failure concerns already sealed objects, not this conversion.
	 * It must never inherit the compare-only unavailability permission. */
	if (queue_deferred_fence(&fence_oids, err))
		die(_("textil-ext: early durability fence failed: %s"), err->buf);

	/* The parser validated the inline hex pointer, including empty input. */
	hex = pointers.items[0].string;
	len = strlen(hex) / 2;
	strbuf_reset(dst);
	strbuf_grow(dst, len);
	hex_to_bytes((unsigned char *)dst->buf, hex, len);
	strbuf_setlen(dst, len);
	ret = TEXTIL_EXT_EXECUTOR_OK;
done:
	string_list_clear(&pointers, 0);
	string_list_clear(&fence_oids, 0);
	return ret;
}

/* --- Checkin convert one-to-buf helper ---------------------------------- */

enum textil_ext_executor_status textil_ext_checkin_convert_one_to_buf(
	const char *path,
	const char *src, size_t src_len,
	const char *attr_filter,
	const struct textil_ext_eval_result *eval_result,
	const char *repo_root,
	int hash_only,
	struct strbuf *dst,
	struct strbuf *err)
{
	struct textil_ext_takeover_batch batch;
	struct textil_ext_takeover_item item;
	struct strbuf tmp_path = STRBUF_INIT;
	int tmp_fd;
	enum textil_ext_executor_status ret;

	memset(&batch, 0, sizeof(batch));
	memset(&item, 0, sizeof(item));
	batch.hash_only = hash_only;

	/* Write working tree content to a temp file for backend input.
	 * Use the resolved gitdir (works for linked worktrees where
	 * .git is a file pointing to the real gitdir).
	 * Absolutize the gitdir so the path is valid regardless of CWD
	 * (the backend reads this path from its own process context).
	 */
	strbuf_add_absolute_path(&tmp_path, repo_get_git_dir(the_repository));
	strbuf_addstr(&tmp_path, "/textil-tmp-XXXXXX");
	tmp_fd = git_mkstemp_mode(tmp_path.buf, 0600);
	if (tmp_fd < 0) {
		error_errno("textil-ext: cannot create temp file for checkin");
		strbuf_release(&tmp_path);
		return TEXTIL_EXT_EXECUTOR_ERROR;
	}
	if (write_in_full(tmp_fd, src, src_len) < 0) {
		error_errno("textil-ext: write to temp file failed");
		close(tmp_fd);
		unlink(tmp_path.buf);
		strbuf_release(&tmp_path);
		return TEXTIL_EXT_EXECUTOR_ERROR;
	}
	close(tmp_fd);

	item.path = xstrdup(path);
	item.rule_id = eval_result->rule_id;
	item.attr_filter = attr_filter ? xstrdup(attr_filter) : NULL;
	item.blob_oid = NULL;
	item.input_path = strbuf_detach(&tmp_path, NULL);
	item.is_regular_file = 1;
	item.strict = eval_result->strict;
	item.capabilities = eval_result->capabilities;
	item.nr_capabilities = eval_result->nr_capabilities;

	ret = run_single_checkin(&batch, &item, repo_root, path, dst, err);

	/* Remove temp input file */
	if (item.input_path)
		unlink(item.input_path);
	textil_ext_takeover_batch_release(&batch);
	return ret;
}

/* --- Checkin convert fd-to-buf helper (streaming, no full-memory copy) --- */

enum textil_ext_executor_status textil_ext_checkin_convert_fd_to_buf(
	const char *path,
	int input_fd,
	const char *input_path,
	const char *attr_filter,
	const struct textil_ext_eval_result *eval_result,
	const char *repo_root,
	int hash_only,
	struct strbuf *dst,
	struct strbuf *err)
{
	struct textil_ext_takeover_batch batch;
	struct textil_ext_takeover_item item;
	struct strbuf tmp_path = STRBUF_INIT;
	int tmp_fd = -1;
	enum textil_ext_executor_status ret;
	int remove_input_path = 0;

	memset(&batch, 0, sizeof(batch));
	memset(&item, 0, sizeof(item));
	batch.hash_only = hash_only;

	/* index_path() names the exact file backing input_fd. The backend can
	 * stream that file directly instead of duplicating large assets in the
	 * Git directory. Other callers retain the snapshot temp file.
	 */
	if (input_path) {
		strbuf_add_absolute_path(&tmp_path, input_path);
	} else {
		strbuf_add_absolute_path(&tmp_path,
					 repo_get_git_dir(the_repository));
		strbuf_addstr(&tmp_path, "/textil-tmp-XXXXXX");
		tmp_fd = git_mkstemp_mode(tmp_path.buf, 0600);
		if (tmp_fd < 0) {
			error_errno("textil-ext: cannot create "
				    "checkin temp file");
			strbuf_release(&tmp_path);
			return TEXTIL_EXT_EXECUTOR_ERROR;
		}
		remove_input_path = 1;
		if (copy_fd(input_fd, tmp_fd)) {
			error("textil-ext: cannot stream input to temp file");
			close(tmp_fd);
			unlink(tmp_path.buf);
			strbuf_release(&tmp_path);
			return TEXTIL_EXT_EXECUTOR_ERROR;
		}
		close(tmp_fd);
	}

	item.path = xstrdup(path);
	item.rule_id = eval_result->rule_id;
	item.attr_filter = attr_filter ? xstrdup(attr_filter) : NULL;
	item.blob_oid = NULL;
	item.input_path = strbuf_detach(&tmp_path, NULL);
	item.is_regular_file = 1;
	item.strict = eval_result->strict;
	item.capabilities = eval_result->capabilities;
	item.nr_capabilities = eval_result->nr_capabilities;

	ret = run_single_checkin(&batch, &item, repo_root, path, dst, err);

	if (remove_input_path && item.input_path)
		unlink(item.input_path);
	textil_ext_takeover_batch_release(&batch);
	return ret;
}

/*
 * The controller duplicates this exact still-open output. A pathname from a
 * filter is not an output identity. Errors never fall through to a byte copy.
 */
int textil_ext_try_install_placeholder(const char *path,
	const struct object_id *oid, const char *filter,
	const struct textil_ext_eval_result *eval, int out_fd,
	const struct textil_ext_output_index *output_index, struct strbuf *err)
{
#if defined(GIT_WINDOWS_NATIVE) && defined(SUPPORTS_SIMPLE_IPC)
	struct textil_ext_takeover_batch batch = { 0 };
	struct textil_ext_takeover_item item = { 0 };
	struct strbuf root = STRBUF_INIT;
	enum textil_ext_executor_status status;
	int ret;

	textil_ext_resolve_worktree_root(&root);
	item.path = xstrdup(path);
	item.rule_id = eval->rule_id;
	item.attr_filter = filter ? xstrdup(filter) : NULL;
	item.blob_oid = xstrdup(oid_to_hex(oid));
	item.is_regular_file = 1;
	item.strict = eval->strict;
	item.capabilities = eval->capabilities;
	item.nr_capabilities = eval->nr_capabilities;
	batch.phase = TEXTIL_EXT_EXEC_PHASE_CHECKOUT_FILE;
	batch.operation = "checkout";
	batch.repo_root = root.buf;
	batch.items = &item;
	batch.nr_items = 1;
	batch.output_handle = (uint64_t)(uintptr_t)_get_osfhandle(out_fd);
	batch.output_process = GetCurrentProcessId();
	batch.output_index = *output_index;
	{
		int is_pointer;
		if (blob_oid_is_pointer(oid, NULL, &is_pointer, &item.pointer_hex, err))
			ret = -1;
		else {
			status = textil_ext_execute_takeover_batch(&batch, err);
			ret = status != TEXTIL_EXT_EXECUTOR_OK ? -1 : item.projected == 2;
		}
	}
	textil_ext_takeover_batch_release(&batch);
	strbuf_release(&root);
	return ret;
#else
	return 0;
#endif
}

struct tempfile *textil_ext_open_checkout_temp(const char *path, unsigned int mode)
{
	struct strbuf pattern = STRBUF_INIT;
	struct tempfile *temp;
	strbuf_addf(&pattern, "%s.textil-XXXXXX", path);
	/* Counted by tests: ordinary eager outputs never create this sibling. */
	trace2_region_enter("textil-ext", "checkout_temp", the_repository);
	temp = mks_tempfile_m(pattern.buf, mode);
	trace2_region_leave("textil-ext", "checkout_temp", the_repository);
	strbuf_release(&pattern);
	return temp;
}

/* Native no-replace publication preserves Git's O_EXCL dirty/race admission. */
int textil_ext_publish_checkout_temp(struct tempfile **temp, const char *path)
{
	const char *source = get_tempfile_path(*temp);
#ifdef GIT_WINDOWS_NATIVE
	wchar_t old_path[MAX_LONG_PATH], new_path[MAX_LONG_PATH];
	if (xutftowcs_long_path(old_path, source) < 0 ||
	    xutftowcs_long_path(new_path, path) < 0)
		return -1;
	if (!MoveFileExW(old_path, new_path, 0)) {
		errno = err_win_to_posix(GetLastError());
		return -1;
	}
#else
	/* Link publishes the exact inode without replacing an existing output. */
	if (link(source, path))
		return -1;
#endif
	/* Publication succeeded; the old name is no longer an owned output.
	 * delete_tempfile also deregisters a Windows source already moved away. */
	return delete_tempfile(temp);
}

int textil_ext_open_clean_input(struct index_state *index, const char *path)
{
#ifdef GIT_WINDOWS_NATIVE
	struct conv_attrs ca;
	struct textil_ext_eval_result eval;
	convert_attrs(index, &ca, path);
	textil_ext_evaluate_for_checkin(conv_attrs_filter_name(&ca), 1, &eval);
	if (eval.matched && eval.action == TEXTIL_ACTION_TAKEOVER &&
	    textil_ext_identity_conversion(&ca)) {
		wchar_t wide[MAX_LONG_PATH];
		HANDLE handle;
		int fd;
		if (xutftowcs_long_path(wide, path) < 0)
			return -1;
		handle = CreateFileW(wide, FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
		if (handle == INVALID_HANDLE_VALUE) {
			errno = err_win_to_posix(GetLastError());
			return -1;
		}
		fd = _open_osfhandle((intptr_t)handle, O_RDONLY | O_BINARY | O_NOINHERIT);
		if (fd < 0)
			CloseHandle(handle);
		return fd;
	}
#endif
	return git_open_cloexec(path, O_RDONLY);
}
