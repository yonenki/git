#!/bin/sh

test_description='textil: git directories longer than PATH_MAX - 40 on Windows

A submodule git directory (.git/modules/<a>/modules/<b>) is reached through
its gitfile, which Git resolves to an absolute path, or through an absolute
$GIT_DIR. Git must work with such git directories up to the length Windows
can make the current directory (258 UTF-16 units; the setup changes into the
git directory to resolve a relative core.worktree), including the builtin
fsmonitor whose pipe name is derived from the git directory, and say that
the path is too long beyond. Lengths are those of the Windows path; the old
limit counted UTF-8 bytes.'

TEST_NO_CREATE_REPO=1
. ./test-lib.sh

if ! test_have_prereq MINGW
then
	skip_all='skipping Windows-specific tests'
	test_done
fi

# The Windows path of the trash directory. Only ASCII paths can be measured
# with ${#var} under LC_ALL=C.
TRASH_W=$(pwd -W)
case "$TRASH_W" in
*[!\ -~]*)
	skip_all='trash directory path is not ASCII'
	test_done
	;;
esac
if test ${#TRASH_W} -gt 150
then
	skip_all='trash directory path too long to place a 221-character git directory'
	test_done
fi

# What Textil passes to every Git it runs (`-c core.longpaths=true`); Git
# hands it to the Git processes it spawns in the same way.
GIT_CONFIG_PARAMETERS="'core.longpaths'='true'"
export GIT_CONFIG_PARAMETERS

repeat () {
	printf "%$2s" "" | sed "s/ /$1/g"
}

# The git directory g<label>/xxx... whose Windows path has <len> characters.
# usage: long_gitdir <len> [<label>, default <len>]
long_gitdir () {
	set -- "$1" "${2:-$1}" &&
	echo "g$2/$(repeat x $(($1 - ${#TRASH_W} - ${#2} - 3)))"
}

# Clone upstream.git into w<label> and move its git directory to <gitdir>
# (relative to the trash directory), connected the way submodules are: a
# relative gitfile and a relative core.worktree.
make_long_repo () {
	git clone -q upstream.git "w$1" &&
	mkdir -p "${2%/*}" &&
	mv "w$1/.git" "$2" &&
	echo "gitdir: ../$2" >"w$1/.git" &&
	git config -f "$2/config" core.worktree \
		"$(echo "$2" | sed "s|[^/][^/]*|..|g")/w$1" &&
	test "$(printf "%s/%s" "$TRASH_W" "$2" | wc -c)" = "$3"
}

test_expect_success 'setup' '
	git config --global protocol.file.allow always &&
	git init -q --bare upstream.git &&
	git init -q seed &&
	test_commit -C seed first &&
	git -C seed push -q ../upstream.git HEAD:refs/heads/main &&
	git -C upstream.git symbolic-ref HEAD refs/heads/main &&
	test_commit -C seed second &&
	git -C seed push -q ../upstream.git HEAD:refs/heads/next
'

# Nothing but the requested output is printed (no warnings about files of
# the git directory that could not be read).
for len in 221 251 258
do
	test_expect_success "$len-character git directory: discovery through the gitfile" '
		gitdir=$(long_gitdir $len) &&
		make_long_repo $len "$gitdir" $len &&
		git -C seed rev-parse HEAD~1 HEAD >expect &&
		(
			cd w$len &&
			git status --short >../status 2>../err &&
			git rev-parse HEAD >../actual 2>>../err &&
			git config --add submodule.active . 2>>../err &&
			git config --get submodule.active >/dev/null 2>>../err &&
			git fetch -q origin next 2>>../err &&
			git rev-parse FETCH_HEAD >>../actual 2>>../err
		) &&
		test_must_be_empty status &&
		test_must_be_empty err &&
		test_cmp expect actual
	'

	test_expect_success "$len-character git directory: absolute \$GIT_DIR" '
		gitdir=$(long_gitdir $len) &&
		git -C seed rev-parse HEAD~1 HEAD~1 >expect &&
		(
			cd w$len &&
			GIT_DIR="$TRASH_W/$gitdir" &&
			export GIT_DIR &&
			git status --short >../status 2>../err &&
			git rev-parse HEAD >../actual 2>>../err &&
			git config core.abbrev 12 2>>../err &&
			test "$(git config core.abbrev)" = 12 &&
			git fetch -q origin main 2>>../err &&
			git rev-parse FETCH_HEAD >>../actual 2>>../err
		) &&
		test_must_be_empty status &&
		test_must_be_empty err &&
		test_cmp expect actual
	'
done

test_expect_success 'git directory over 220 UTF-8 bytes but not 220 characters' '
	jp=$(repeat "あ" 40) &&
	pad=$(repeat y $((200 - 40 - ${#TRASH_W} - 4))) &&
	gitdir="j/$pad/$jp" &&
	make_long_repo jp "$gitdir" $((200 + 2 * 40)) &&
	git -C seed rev-parse HEAD >expect &&
	(
		cd wjp &&
		git status --short >../status 2>../err &&
		git fetch -q origin next 2>>../err &&
		GIT_DIR="$TRASH_W/$gitdir" git rev-parse FETCH_HEAD >../actual 2>>../err
	) &&
	test_must_be_empty status &&
	test_must_be_empty err &&
	test_cmp expect actual
'

# parent -> child -> grandchild sources for a clone r<label> whose grandchild
# git directory r<label>/.git/modules/c/modules/<grand> has <len> characters.
# usage: make_nested_sources <len> [<label> [<grandchild url>]]
make_nested_sources () {
	set -- "$1" "${2:-$1}" "${3:-../g${2:-$1}-src}" &&
	grand=$(repeat z $(($1 - ${#TRASH_W} - ${#2} - 26))) &&
	rm -rf p$2-src c$2-src g$2-src r$2 &&
	git init -q g$2-src &&
	test_commit -C g$2-src grand &&
	git init -q c$2-src &&
	git -C c$2-src submodule add -q "$3" "$grand" &&
	git -C c$2-src commit -qm grand &&
	git init -q p$2-src &&
	git -C p$2-src submodule add -q ../c$2-src c &&
	git -C p$2-src commit -qm child &&
	test "$(printf "%s/r%s/.git/modules/c/modules/%s" \
		"$TRASH_W" $2 "$grand" | wc -c)" = $1
}

# What Textil does in the grandchild after the clone (#9367): select every
# submodule added later, then fetch. Nothing is printed on the way.
for len in 221 251 258
do
	test_expect_success "recursive clone: $len-character grandchild git directory" '
		make_nested_sources $len &&
		git clone -q --recurse-submodules p$len-src r$len 2>err &&
		(
			cd r$len/c/"$grand" &&
			git config --add submodule.active . 2>>../../../err &&
			git fetch -q 2>>../../../err &&
			git rev-parse HEAD >actual &&
			git -C ../../../g$len-src rev-parse HEAD >expect &&
			test_cmp expect actual
		) &&
		test_must_be_empty err
	'
done

# The pipe name of the fsmonitor of <gitdir>: the realpath of its socket with
# "X:" as "X_" and "\" separators, or its SHA-256 when the name is too long.
# (test-tool does not read core.longpaths, so resolve only the trash
# directory; the components below it are spelled as created.)
fsmonitor_pipe_path () {
	printf "%s/%s/fsmonitor--daemon.ipc" \
		"$(test-tool path-utils real_path .)" "$1" |
	sed -e "s|^\(.\):|\1_|" -e "s|/|\\\\|g"
}

fsmonitor_pipe () {
	path=$(fsmonitor_pipe_path "$1") &&
	case "$2" in
	path)
		printf "\\\\\\\\.\\\\pipe\\\\%s" "$path" ;;
	hash)
		printf "\\\\\\\\.\\\\pipe\\\\git-ipc-%s" \
			"$(printf "%s" "$path" | test-tool sha256)" ;;
	esac
}

# Start the daemon of worktree <dir>. It is also stopped at exit, so that a
# test failing under --immediate does not leave it running.
start_daemon () {
	test_atexit "git -C $1 fsmonitor--daemon stop 2>/dev/null || :" &&
	git -C "$1" fsmonitor--daemon start
}

# "git status" in worktree <dir> got an answer from its daemon, instead of
# falling back to a full scan after a failed query.
status_answered_by_daemon () {
	GIT_TRACE2_EVENT="$TRASH_W/trace-$1" \
		git -C "$1" -c core.fsmonitor=true status --short >actual &&
	test_must_be_empty actual &&
	sed -n "s/.*\"category\":\"fsm_client\",\"key\":\"query\/response-length\",\"value\":\"*\([0-9]*\).*/\1/p" \
		"trace-$1" >length &&
	test_line_count = 1 length &&
	test $(cat length) -gt 0
}

test_expect_success FSMONITOR_DAEMON '228-character git directory: fsmonitor pipe name is unchanged' '
	gitdir=$(long_gitdir 228) &&
	make_long_repo 228 "$gitdir" 228 &&
	start_daemon w228 &&
	pipe=$(fsmonitor_pipe "$gitdir" path) &&
	test $(printf "%s" "$pipe" | wc -c) = 259 &&
	test-tool simple-ipc is-active --name="$pipe" &&
	status_answered_by_daemon w228 &&
	git -C w228 fsmonitor--daemon stop
'

for len in 229 258
do
	test_expect_success FSMONITOR_DAEMON "$len-character git directory: fsmonitor" '
		gitdir=$(long_gitdir $len f$len) &&
		make_long_repo f$len "$gitdir" $len &&
		start_daemon wf$len &&
		git -C wf$len fsmonitor--daemon status &&
		test-tool simple-ipc is-active --name="$(fsmonitor_pipe "$gitdir" hash)" &&
		status_answered_by_daemon wf$len &&

		# the same git directory spelled in another case and with
		# backslashes reaches the same daemon
		other=$(printf "%s/%s" "$TRASH_W" "$gitdir" | tr "a-z/" "A-Z\\\\") &&
		GIT_DIR="$other" git -C wf$len fsmonitor--daemon status &&
		git -C wf$len fsmonitor--daemon stop
	'
done

# Long paths are only the default until the configuration is read; after
# that, core.longpaths=false is obeyed. The setup still finds the
# 258-character git directory, but reading its files then fails.
test_expect_success '258-character git directory: core.longpaths=false is obeyed after the setup' '
	gitdir=$(long_gitdir 258) &&
	no_long_paths="'\''core.longpaths'\''='\''false'\''" &&
	env GIT_CONFIG_PARAMETERS="$no_long_paths" \
		git -C w258 rev-parse --absolute-git-dir >actual 2>/dev/null &&
	echo "$TRASH_W/$gitdir" >expect &&
	test_cmp expect actual &&
	test_must_fail env GIT_CONFIG_PARAMETERS="$no_long_paths" \
		git -C w258 status 2>err &&
	test_grep "Filename too long" err
'

# From 259 characters on, Windows cannot make the git directory the current
# directory, which the setup does to resolve the relative core.worktree of a
# submodule. Git says the path is too long.
for len in 259 270
do
	test_expect_success "$len-character git directory: path too long" '
		gitdir=$(long_gitdir $len) &&
		make_long_repo $len "$gitdir" $len &&
		echo "fatal: git directory path is too long: '\''$TRASH_W/$gitdir'\''" >expect &&
		test_must_fail git -C w$len status 2>err &&
		test_cmp expect err &&
		test_must_fail env GIT_DIR="$TRASH_W/$gitdir" git -C w$len status 2>err &&
		test_cmp expect err
	'
done

# Textil clones a nested submodule over file:// with
# "submodule--helper update" in the child; the fetch of the clone fails in
# the new 259-character git directory with the same message.
test_expect_success 'submodule--helper update: 259-character git directory' '
	make_nested_sources 259 259p "file:///$TRASH_W/g259p-src" &&
	git clone -q p259p-src r259p &&
	git -C r259p submodule update -q --init &&
	git -C r259p/c submodule init -q &&
	test_must_fail git -C r259p/c -c submodule.recurse=false --literal-pathspecs \
		submodule--helper update -- "$grand" 2>err &&
	test_grep -Fx "fatal: git directory path is too long: '\''$TRASH_W/r259p/.git/modules/c/modules/$grand'\''" err
'

# The setup reads objects/info/alternates before the configuration; the
# objects it names are found in long git directories too.
for len in 236 258
do
	test_expect_success "$len-character git directory: alternates" '
		gitdir=$(long_gitdir $len a$len) &&
		make_long_repo a$len "$gitdir" $len &&
		git init -q --bare alt$len.git &&
		git -C seed commit -q --allow-empty -m "only in alt$len" &&
		git -C seed push -q ../alt$len.git HEAD:refs/heads/alt &&
		printf "%s/alt%s.git/objects\n" "$TRASH_W" $len \
			>"$gitdir/objects/info/alternates" &&
		git -C seed rev-parse HEAD >expect &&
		git -C wa$len cat-file -e $(cat expect) 2>err &&
		test_must_be_empty err &&
		git -C seed reset -q --hard HEAD~1
	'
done

# Textil keeps the textil-ext policy under the git directory and Git reads it
# at startup, before the configuration; content that is converted from
# memory (here hash-object --stdin) is handed to the controller as a
# <gitdir>/textil-tmp-XXXXXX path. For a 258-character git directory this
# checks that the 296-character policy is read and that Git creates the
# 277-character temp file and sends its path. The test controller answers
# without opening that file, so reading it back is not checked here.
test_expect_success '258-character git directory: textil-ext policy and checkin temp file' '
	gitdir=$(long_gitdir 258 x258) &&
	make_long_repo x258 "$gitdir" 258 &&
	policy="$TRASH_W/$gitdir/textil/runtime/git-ext/policy.v1.json" &&
	mkdir -p "$gitdir/textil/runtime/git-ext" &&
	cat >"$gitdir/textil/runtime/git-ext/policy.v1.json" <<-\EOF &&
	{
	  "version": "v1",
	  "rules": [
	    {
	      "id": "lfs-takeover",
	      "phases": ["checkin_convert"],
	      "selector": {
		"attr_filter_equals": "lfs",
		"regular_file_only": true
	      },
	      "action": "takeover",
	      "strict": true,
	      "fallback": "deny",
	      "required_capabilities": ["lfs-checkin-convert"]
	    }
	  ]
	}
	EOF
	ipc="$TRASH_DIRECTORY/textil-ext-x258" &&
	test_atexit "test-tool textil-ext-executor-server stop-daemon --name=\"$ipc\" 2>/dev/null || :" &&
	test-tool textil-ext-executor-server start-daemon \
		--name="$ipc" --reply-mode=checkin-convert-checkin &&
	echo "*.bin filter=lfs diff=lfs merge=lfs -text" >wx258/.gitattributes &&
	echo binary >wx258/a.bin &&
	(
		cd wx258 &&
		TEXTIL_GIT_EXT_POLICY_PATH="$policy" &&
		TEXTIL_GIT_EXT_POLICY_VERSION=v1 &&
		TEXTIL_GIT_EXT_ENDPOINT="$ipc" &&
		export TEXTIL_GIT_EXT_POLICY_PATH TEXTIL_GIT_EXT_POLICY_VERSION \
			TEXTIL_GIT_EXT_ENDPOINT &&
		git status --porcelain >../status 2>../err &&
		git add .gitattributes a.bin 2>>../err &&
		git show :a.bin >../staged &&
		git commit -qm lfs 2>>../err &&
		GIT_TRACE_PACKET="$TRASH_W/packets-x258" \
			git hash-object --path=a.bin --stdin <a.bin >../hashed 2>>../err &&
		git rev-parse :a.bin >../expect-hash
	) &&
	test_must_be_empty err &&
	test_grep "^?? a.bin\$" status &&
	test_grep "version https://git-lfs.github.com/spec/v1" staged &&
	test_cmp expect-hash hashed &&
	test_grep -F "> input_path=$TRASH_W/$gitdir/textil-tmp-" packets-x258 &&
	test-tool textil-ext-executor-server stop-daemon --name="$ipc"
'

test_done
