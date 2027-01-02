#!/bin/sh

test_description='writing packed blobs to the worktree creates no temporary file

Git reads a blob up to core.bigFileThreshold, and the bases of its delta, in
memory. One temporary file for each blob and each delta step made a switch over
many files several times as slow as it has to be.
'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

test_expect_success 'setup: two versions, one a delta of the other' '
	test_seq 1 2000 >file &&
	echo whole >whole &&
	git add file whole &&
	git commit -m first &&
	git tag first &&
	test_seq 1 2001 >file &&
	echo "another whole" >whole &&
	git commit -am second &&
	git tag second &&
	git repack -adf &&
	git rev-parse first:file second:file >blobs &&
	git cat-file --batch-check="%(deltabase)" <blobs >bases &&
	grep -F -f blobs bases
'

# No temporary file can be created in a directory that does not exist, and Git
# says so for each one it tries to create, even where it then reads in memory.
check_command () {
	from=$1 to=$2 command=$3 &&
	test_expect_success "$command" '
		git checkout --detach "$from" &&
		env TMPDIR="$PWD/missing" git $command 2>err &&
		test_grep ! "^error" err &&
		git show "$to:file" >expect &&
		test_cmp expect file &&
		git show "$to:whole" >expect &&
		test_cmp expect whole
	'
}

check_command first second "switch --detach second"
check_command second first "switch --detach first"
check_command first second "merge --ff-only second"
check_command first second "reset --hard second"
check_command first second "checkout second -- ."

test_expect_success 'cat-file' '
	test_seq 1 2000 >expect &&
	env TMPDIR="$PWD/missing" git cat-file blob first:file >actual 2>err &&
	test_must_be_empty err &&
	test_cmp expect actual
'

test_done
