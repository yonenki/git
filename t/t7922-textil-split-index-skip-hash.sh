#!/bin/sh

test_description='a split index keeps its entries with index.skipHash

The main index names the shared index by its checksum, and an all-zero name
means that there is no shared index.'

. ./test-lib.sh

# We need total control of index splitting here
sane_unset GIT_TEST_SPLIT_INDEX

# Run the same command in the split and in the plain repository.
both () {
	(cd split && "$@") &&
	(cd plain && "$@")
}

add_file () {
	echo "$1" >"$1" &&
	git add "$1"
}

assert_same_index () {
	for repo in split plain
	do
		git -C $repo ls-files -s >$repo-entries &&
		git -C $repo status --porcelain >$repo-status &&
		git -C $repo fsck || return 1
	done &&
	test_cmp plain-entries split-entries &&
	test_cmp plain-status split-status
}

# The main index has no checksum, the shared index has the one that names it.
assert_checksums () {
	test_trailing_hash split/.git/index >hash &&
	test_oid zero >expect &&
	test_cmp expect hash &&
	(cd split && test-tool dump-split-index .git/index) >dump &&
	base=$(sed -n "s/^base //p" dump) &&
	test_trailing_hash split/.git/sharedindex.$base >hash &&
	echo $base >expect &&
	test_cmp expect hash &&
	test "$base" != "$(test_oid zero)"
}

test_expect_success 'setup' '
	git init split &&
	git init plain &&
	both git config index.skipHash true &&
	git -C split config core.splitIndex true
'

test_expect_success 'files added by several commands stay in the index' '
	for i in $(test_seq 12)
	do
		both add_file file-$i || return 1
	done &&
	assert_same_index &&
	test_line_count = 12 split-entries &&
	assert_checksums
'

test_expect_success 'changes against the shared index stay in the index' '
	both git commit -q -m base &&
	both add_file one-more &&
	both git rm -q --cached file-3 &&
	assert_same_index &&
	test_line_count = 12 split-entries &&
	assert_checksums
'

test_done
