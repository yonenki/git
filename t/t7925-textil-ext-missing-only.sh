#!/bin/sh

test_description='textil-ext: checkout-index that places only what is missing'

. ./test-lib.sh

test_expect_success 'setup' '
	echo one >one && echo two >two && echo three >three &&
	git add . && git commit -m base &&
	rm one two three
'

test_expect_success 'a file that is there stays, and the others are placed and recorded' '
	echo mine >two &&
	git ls-files -z >paths &&
	git checkout-index -u -z --stdin --textil-missing-only <paths 2>err &&
	test_must_be_empty err &&
	echo mine >expect && test_cmp expect two &&
	echo one >expect && test_cmp expect one &&
	echo two >expect && git diff-files --name-only >actual && test_cmp expect actual
'

test_expect_success 'without the option it stays an error that records nothing' '
	rm one three &&
	git read-tree HEAD &&
	test_must_fail git checkout-index -u -z --stdin <paths 2>err &&
	test_grep "two already exists" err
'

test_expect_success 'a file that cannot be placed is an error' '
	rm -f one two three && git read-tree HEAD &&
	blob=$(git rev-parse :three) &&
	object=.git/objects/$(test_oid_to_path "$blob") &&
	mv "$object" saved &&
	test_when_finished "mv saved \"$object\"" &&
	echo mine >two &&
	test_must_fail git checkout-index -u -z --stdin --textil-missing-only <paths &&
	echo mine >expect && test_cmp expect two
'

test_done
