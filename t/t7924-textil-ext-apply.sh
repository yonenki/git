#!/bin/sh

test_description='textil-ext: git apply writes the content of LFS files as a checkout does'

. ./test-lib.sh

test-tool textil-ext-executor-server SUPPORTS_SIMPLE_IPC || {
	skip_all='simple IPC not supported on this platform'
	test_done
}

IPC_PATH="$TRASH_DIRECTORY/textil-apply"

stop_server () {
	test-tool textil-ext-executor-server stop-daemon --name="$IPC_PATH" 2>/dev/null
	return 0
}

restart_server () {
	stop_server &&
	test-tool textil-ext-executor-server start-daemon --name="$IPC_PATH" --reply-mode="$1" &&
	test-tool textil-ext-executor-server is-active --name="$IPC_PATH"
}

ext_git () {
	env TEXTIL_GIT_EXT_POLICY_PATH="$TRASH_DIRECTORY/policy.json" \
		TEXTIL_GIT_EXT_POLICY_VERSION=v1 TEXTIL_GIT_EXT_ENDPOINT="$IPC_PATH" git "$@"
}

ext_must_fail () {
	test_must_fail env TEXTIL_GIT_EXT_POLICY_PATH="$TRASH_DIRECTORY/policy.json" \
		TEXTIL_GIT_EXT_POLICY_VERSION=v1 TEXTIL_GIT_EXT_ENDPOINT="$IPC_PATH" git "$@"
}

write_pointer () {
	printf "version https://git-lfs.github.com/spec/v1\noid sha256:%s\nsize %d\n" \
		"$(printf "%064d" "$1")" "$1"
}

test_expect_success 'setup' '
	test_atexit stop_server &&
	cat >policy.json <<-\EOF &&
	{
	  "version": "v1",
	  "rules": [
	    {
	      "id": "lfs-takeover",
	      "phases": ["materialize"],
	      "selector": {
	        "attr_filter_equals": "lfs",
	        "regular_file_only": true
	      },
	      "action": "takeover",
	      "strict": true,
	      "fallback": "deny",
	      "required_capabilities": ["lfs-smudge"]
	    }
	  ]
	}
	EOF
	echo "*.bin filter=lfs -text" >.gitattributes &&
	write_pointer 1 >asset.bin &&
	echo one >plain.txt &&
	git add .gitattributes asset.bin plain.txt &&
	git commit -m one &&
	write_pointer 2 >asset.bin &&
	write_pointer 3 >new.bin &&
	echo two >plain.txt &&
	git add asset.bin new.bin plain.txt &&
	git commit -m two &&
	git diff HEAD^ HEAD >patch &&
	git checkout -q HEAD^ &&
	echo materialized-by-textil >content &&
	echo two >two
'

for option in "" --index --3way
do
	test_expect_success "apply $option writes the content, not the pointer" '
		git reset --hard &&
		git clean -fdq -- "*.bin" &&
		restart_server materialize-checkout &&
		ext_git apply $option patch &&
		test_cmp content asset.bin &&
		test_cmp content new.bin &&
		test_cmp two plain.txt
	'
done

test_expect_success 'content that cannot be had leaves every file as it was' '
	git reset --hard &&
	git clean -fdq -- "*.bin" &&
	cp asset.bin asset.before &&
	restart_server materialize-rejected &&
	ext_must_fail apply patch 2>err &&
	test_grep "no file was changed" err &&
	test_cmp asset.before asset.bin &&
	echo one >expect &&
	test_cmp expect plain.txt &&
	test_path_is_missing new.bin
'

test_expect_success 'a copy that fails leaves no part of the file' '
	git reset --hard &&
	git clean -fdq -- "*.bin" &&
	restart_server materialize-checkout-short-source &&
	ext_must_fail apply --include=new.bin patch 2>err &&
	test_grep "failed to write to .new.bin." err &&
	test_path_is_missing new.bin
'

test_expect_success 'a file both sides added is written over the one that is there' '
	git checkout -q -f HEAD &&
	git clean -fdq -- "*.bin" &&
	restart_server materialize-checkout &&
	test_when_finished "git reset --hard && git clean -fdq -- \"*.bin\"" &&
	write_pointer 3 >new.bin &&
	git add new.bin &&
	rm new.bin &&
	ext_git checkout -- new.bin &&
	test_cmp content new.bin &&
	# The index is newer than the file: its stat alone decides.
	test-tool chmtime +60 .git/index &&
	ext_git apply --3way --include=new.bin patch &&
	test_cmp content new.bin
'

test_expect_success 'apply writes a file that is no pointer as it is' '
	git reset --hard &&
	git clean -fdq -- "*.bin" &&
	restart_server materialize-rejected &&
	echo text >expect &&
	test_expect_code 1 git diff --no-index --output=other /dev/null expect &&
	sed "s/expect/text.bin/g" other >other.patch &&
	ext_git apply other.patch &&
	test_cmp expect text.bin
'

test_done
