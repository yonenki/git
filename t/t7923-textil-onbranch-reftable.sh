#!/bin/sh

test_description='includeIf "onbranch:" in every ref format, hash and layout

On Windows, opening a file for reading asked the configuration whether appends
are atomic. While "git config" reads the configuration itself, "onbranch:" opens
the ref store, whose tables are files: the question read the configuration
again, reached "onbranch:" again and stopped at a BUG.'

. ./test-lib.sh

for hash in sha1 sha256
do
	for format in files reftable
	do
		repo=$hash-$format

		test_expect_success "setup $repo" '
			git init -b main --object-format=$hash --ref-format=$format $repo &&
			test_commit -C $repo initial &&
			git -C $repo worktree add -b topic ../$repo-linked &&
			git config --file on-main textil.branch main &&
			git config --file on-topic textil.branch topic &&
			git -C $repo config includeIf.onbranch:main.path "$PWD/on-main" &&
			git -C $repo config includeIf.onbranch:topic.path "$PWD/on-topic"
		'

		for layout in "$repo main" "$repo-linked topic"
		do
			set -- $layout
			dir=$1 branch=$2

			test_expect_success "the configuration of branch $branch applies in $dir" '
				echo $branch >expect &&
				git -C $dir config --get textil.branch >actual &&
				test_cmp expect actual &&
				echo "textil.branch=$branch" >expect &&
				git -C $dir config --list --includes >list &&
				grep "^textil\.branch=" list >actual &&
				test_cmp expect actual
			'

			test_expect_success "rev-parse and status work in $dir" '
				echo refs/heads/$branch >expect &&
				git -C $dir rev-parse --symbolic-full-name HEAD >actual &&
				test_cmp expect actual &&
				echo "## $branch" >expect &&
				git -C $dir status --porcelain --branch >actual &&
				test_cmp expect actual
			'
		done
	done
done

test_done
