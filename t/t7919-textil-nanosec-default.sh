#!/bin/sh

test_description='Textil sub-second change detection and its build-time default'

. ./test-lib.sh

test_lazy_prereq DEFAULT_NANOSEC '
	test -n "$DEFAULT_USE_NANOSEC"
'

# Every time below lies in one second of the past, so that only its fraction
# can order two file times.
set_mtime () {
	touch -d "2020-01-01 00:00:00.$1" "$2"
}

# Record "file" in an index that is older ($2) or younger than the file time
# ($1), then rewrite it with the same size and the file time $3.
rewrite_same_size () {
	rm -f .git/index file &&
	printf original >file &&
	set_mtime "$1" file &&
	git add file &&
	set_mtime "$2" .git/index &&
	printf modified >file &&
	set_mtime "$3" file
}

assert_modified () {
	echo file >expect &&
	git "$@" diff-files --name-only >actual &&
	test_cmp expect actual
}

test_expect_success 'setup' '
	# The change time is not under the control of these tests.
	git config core.trustctime false
'

test_expect_success 'core.useNanosec=true tells two times of one second apart' '
	rewrite_same_size 100000000 500000000 200000000 &&
	assert_modified -c core.useNanosec=true
'

test_expect_success DEFAULT_NANOSEC 'the build default tells two times of one second apart' '
	rewrite_same_size 100000000 500000000 200000000 &&
	touch -d "2020-01-01 00:00:10" .git/index &&
	assert_modified
'

test_expect_success !DEFAULT_NANOSEC 'without the build default only seconds are compared' '
	rewrite_same_size 100000000 500000000 200000000 &&
	touch -d "2020-01-01 00:00:10" .git/index &&
	git diff-files --name-only >actual &&
	test_must_be_empty actual
'

test_expect_success 'an explicit core.useNanosec=false compares seconds only' '
	rewrite_same_size 100000000 500000000 200000000 &&
	touch -d "2020-01-01 00:00:10" .git/index &&
	git -c core.useNanosec=false diff-files --name-only >actual &&
	test_must_be_empty actual
'

test_expect_success 'core.useNanosec=false compares content within the second of the index' '
	rewrite_same_size 100000000 500000000 100000000 &&
	assert_modified -c core.useNanosec=false
'

test_expect_success 'a file time without a fraction proves seconds only' '
	rewrite_same_size 000000000 500000000 000000000 &&
	assert_modified -c core.useNanosec=true
'

test_expect_success 'core.checkStat=minimal proves seconds only' '
	rewrite_same_size 100000000 500000000 200000000 &&
	assert_modified -c core.useNanosec=true -c core.checkStat=minimal
'

test_expect_success 'a rewrite right after git add is detected' '
	for option in "" "-c core.useNanosec=false"
	do
		printf original >file &&
		git $option add file &&
		printf modified >file &&
		assert_modified $option || return 1
	done
'

test_done
