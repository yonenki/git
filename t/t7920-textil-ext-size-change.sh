#!/bin/sh

test_description='textil-ext: a size change of an LFS asset needs no content comparison

A path with a conversion is compared by content even when its size changed,
because other bytes can convert to the same blob. The size line of an LFS
pointer decides that question without reading the asset.'

. ./test-lib.sh

test-tool textil-ext-executor-server SUPPORTS_SIMPLE_IPC || {
	skip_all='simple IPC not supported on this platform'
	test_done
}

IPC_PATH="$TRASH_DIRECTORY/textil-size-change"

stop_server () {
	test-tool textil-ext-executor-server stop-daemon --name="$IPC_PATH" 2>/dev/null
	return 0
}

restart_server () {
	stop_server &&
	test-tool textil-ext-executor-server start-daemon --name="$IPC_PATH" --reply-mode="$1" &&
	test-tool textil-ext-executor-server is-active --name="$IPC_PATH"
}

with_policy () {
	env TEXTIL_GIT_EXT_POLICY_PATH="$TRASH_DIRECTORY/policy.json" \
		TEXTIL_GIT_EXT_POLICY_VERSION=v1 \
		TEXTIL_GIT_EXT_ENDPOINT="$IPC_PATH" "$@"
}

# Index a pointer that names $1 bytes and record the stat of a worktree file
# of $2 bytes, as a materialized checkout of it would.
prepare_asset () {
	cat >pointer <<-EOF &&
	version https://git-lfs.github.com/spec/v1
	oid sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
	size $1
	EOF
	prepare_pointer "$2"
}

# As prepare_asset, with the text that "pointer" already has.
prepare_pointer () {
	oid=$(git hash-object -w --no-filters pointer) &&
	git update-index --add --cacheinfo "100644,$oid,asset.bin" &&
	test-tool genzeros "$1" >asset.bin &&
	printf "asset.bin\0" | git update-index --textil-materialized -z --stdin
}

assert_modified_without_clean () {
	with_policy git status --porcelain -- asset.bin >actual &&
	test_grep "^.M asset.bin" actual &&
	with_policy git diff-files --name-only -- asset.bin >actual &&
	echo asset.bin >expect &&
	test_cmp expect actual
}

# The server rejects every conversion, so a content comparison is fatal.
assert_content_compared () {
	test_must_fail env TEXTIL_GIT_EXT_POLICY_PATH="$TRASH_DIRECTORY/policy.json" \
		TEXTIL_GIT_EXT_POLICY_VERSION=v1 \
		TEXTIL_GIT_EXT_ENDPOINT="$IPC_PATH" \
		git update-index --refresh 2>err &&
	test_grep "checkin_convert failed for .asset.bin." err
}

test_expect_success 'setup' '
	test_atexit stop_server &&
	cat >policy.json <<-\EOF &&
	{"version":"v1","rules":[{"id":"lfs-takeover","phases":["checkin_convert"],"selector":{"attr_filter_equals":"lfs","regular_file_only":true},"action":"takeover","strict":true,"fallback":"deny","required_capabilities":["lfs-checkin-convert"]}]}
	EOF
	cat >.gitattributes <<-\EOF &&
	*.bin filter=lfs -text
	*.txt text eol=lf
	*.up filter=upper
	EOF
	git add .gitattributes &&
	git commit -m attributes &&
	restart_server rejected
'

test_expect_success 'a resized asset is modified without a conversion' '
	prepare_asset 10000 10000 &&
	test-tool genzeros 1 >>asset.bin &&
	assert_modified_without_clean
'

test_expect_success 'an asset without a recorded stat is modified without a conversion' '
	prepare_asset 10000 10000 &&
	printf "100644 %s\tasset.bin\n" "$oid" | git update-index --index-info &&
	test-tool genzeros 1 >>asset.bin &&
	assert_modified_without_clean
'

test_expect_success 'a pointer with CRLF line endings names the size' '
	printf "version https://git-lfs.github.com/spec/v1\r\noid sha256:%s\r\nsize 10000\r\n" \
		aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa >pointer &&
	prepare_pointer 10000 &&
	test-tool genzeros 1 >>asset.bin &&
	assert_modified_without_clean
'

# What the clean conversion does not accept as a pointer names no size.
for case in \
	"no size:" \
	"a second size:size 10000\nsize 10000\n" \
	"a size beyond 64 bits:size 18446744073709561616\n" \
	"a size that is no decimal:size 0x2710\n" \
	"an extension:size 10000\next-0-foo sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n" \
	"another line:size 10000\nother\n"
do
	test_expect_success "a pointer with ${case%%:*} compares content" "
		printf 'version https://git-lfs.github.com/spec/v1\noid sha256:%s\n${case#*:}' \
			aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa >pointer &&
		prepare_pointer 10000 &&
		test-tool genzeros 1 >>asset.bin &&
		assert_content_compared
	"
done

test_expect_success 'an equal size compares content' '
	prepare_asset 10000 10000 &&
	test-tool chmtime +5 asset.bin &&
	assert_content_compared
'

test_expect_success 'a file that can hold pointer text compares content' '
	prepare_asset 10000 10000 &&
	test-tool genzeros 100 >asset.bin &&
	assert_content_compared
'

test_expect_success 'a blob that is not a pointer compares content' '
	prepare_asset 10000 10000 &&
	oid=$(echo "size 10000" | git hash-object -w --stdin) &&
	git update-index --cacheinfo "100644,$oid,asset.bin" &&
	assert_content_compared
'

test_expect_success 'pointer text in the worktree is clean' '
	restart_server checkin-content &&
	prepare_asset 10000 10000 &&
	cp pointer asset.bin &&
	with_policy git update-index --refresh &&
	with_policy git status --porcelain -- asset.bin >actual &&
	test_grep "^A  asset.bin" actual
'

test_expect_success 'a line ending rewrite of a text file is clean' '
	restart_server rejected &&
	git rm -q --cached asset.bin &&
	printf "one\ntwo\n" >file.txt &&
	git add file.txt &&
	printf "one\r\ntwo\r\n" >file.txt &&
	with_policy git diff-files --name-only -- file.txt >actual &&
	echo file.txt >expect &&
	test_cmp expect actual &&
	with_policy git update-index --refresh
'

test_expect_success 'another filter decides by content after a size change' '
	test_config filter.upper.clean "tr -d x" &&
	echo content >file.up &&
	git add file.up &&
	echo xxcontentxx >file.up &&
	with_policy git status --porcelain -- file.up >actual &&
	echo "A  file.up" >expect &&
	test_cmp expect actual &&
	echo other-content >file.up &&
	with_policy git status --porcelain -- file.up >actual &&
	echo "AM file.up" >expect &&
	test_cmp expect actual
'

test_done
