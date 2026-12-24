#!/bin/sh

test_description='Textil object transactions: what they migrate and what they flush'

. ./test-lib.sh

# A blob above this size goes to the pack of the transaction, a smaller one is
# written loose.
threshold=100

# Write a small file whose blob has the same first byte as the blob of "big",
# so that both would live in one directory of loose objects.
write_shard_mate () {
	big_oid=$(git hash-object "$1") &&
	shard=$(echo "$big_oid" | cut -c1-2) &&
	sed -n "s/^:\([0-9]*\) $shard.*/\1/p" candidates |
		sed -n "$3s/^/content /p" >"$2" &&
	test -s "$2"
}

# A fresh process with an empty view of the object store reads every blob.
assert_index_readable () {
	git ls-files -s | cut -d" " -f2 >oids &&
	git cat-file --batch-check <oids >actual &&
	! grep missing actual &&
	git fsck --no-dangling
}

test_expect_success 'setup' '
	git config core.bigFileThreshold $threshold &&
	git config core.fscache true &&
	printf "/candidate*\n/oids\n/actual\n/trace\n" >.git/info/exclude &&

	# Learn the object IDs of many small contents in a repository of its own.
	git init candidate-repo &&
	awk "BEGIN {
		for (i = 1; i <= 2000; i++) {
			text = \"content \" i \"\\n\"
			printf \"blob\\nmark :%d\\ndata %d\\n%s\\n\", i, length(text), text
		}
	}" >candidate-stream &&
	git -C candidate-repo fast-import --quiet \
		--export-marks=../candidates <candidate-stream
'

test_expect_success 'a loose object after a streamed one of the same directory is kept' '
	test-tool genrandom negative 1000 >1-big &&
	write_shard_mate 1-big 2-small 1 &&
	git add 1-big 2-small &&
	assert_index_readable
'

test_expect_success 'loose objects around a streamed one of the same directory are kept' '
	test-tool genrandom positive 1000 >5-big &&
	write_shard_mate 5-big 4-small 1 &&
	write_shard_mate 5-big 6-small 2 &&
	git add 4-small 5-big 6-small &&
	assert_index_readable
'

# Count the hardware flushes of "git <args>" that belong to loose objects.
assert_loose_flushes () {
	expect=$1 && shift &&
	rm -f trace &&
	GIT_TEST_FSYNC=1 GIT_TRACE2_EVENT="$PWD/trace" \
		git -c core.fsync=loose-object,-pack,-pack-metadata -c core.fsyncMethod=batch "$@" &&
	flushes=$(sed -n "s/.*\"category\":\"fsync\",\"name\":\"hardware-flush\",\"count\":\([0-9]*\).*/\1/p" trace) &&
	test "$expect" = "${flushes:-0}"
}

test_expect_success 'loose objects need one flush together' '
	echo one >loose-1 &&
	echo two >loose-2 &&
	assert_loose_flushes 1 add loose-1 loose-2
'

test_expect_success 'an update of the index alone flushes no object' '
	assert_loose_flushes 0 update-index --textil-materialized loose-1 &&
	assert_loose_flushes 0 update-index --refresh
'

test_expect_success 'an object in the pack of the transaction needs no loose flush' '
	test-tool genrandom packed 1000 >packed &&
	assert_loose_flushes 0 add packed &&
	assert_index_readable
'

test_done
