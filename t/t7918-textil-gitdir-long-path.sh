#!/bin/sh

test_description='textil: git directories longer than PATH_MAX - 40 on Windows

A submodule git directory (.git/modules/<a>/modules/<b>) is reached through
its gitfile, which Git resolves to an absolute path, or through an absolute
$GIT_DIR. Git must work with such git directories up to the length the setup
can open before core.longpaths is read (251 UTF-16 units), including the
builtin fsmonitor whose pipe name is derived from the git directory. Lengths
are those of the Windows path; the old limit counted UTF-8 bytes.'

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

for len in 221 251
do
	test_expect_success "$len-character git directory: discovery through the gitfile" '
		gitdir=$(long_gitdir $len) &&
		make_long_repo $len "$gitdir" $len &&
		git -C seed rev-parse HEAD~1 HEAD >expect &&
		(
			cd w$len &&
			git status --short >../status &&
			git rev-parse HEAD >../actual &&
			git config --add submodule.active . &&
			git config --get submodule.active &&
			git fetch -q origin next &&
			git rev-parse FETCH_HEAD >>../actual
		) &&
		test_must_be_empty status &&
		test_cmp expect actual
	'

	test_expect_success "$len-character git directory: absolute \$GIT_DIR" '
		gitdir=$(long_gitdir $len) &&
		git -C seed rev-parse HEAD~1 HEAD~1 >expect &&
		(
			cd w$len &&
			GIT_DIR="$TRASH_W/$gitdir" &&
			export GIT_DIR &&
			git status --short >../status &&
			git rev-parse HEAD >../actual &&
			git config core.abbrev 12 &&
			test "$(git config core.abbrev)" = 12 &&
			git fetch -q origin main &&
			git rev-parse FETCH_HEAD >>../actual
		) &&
		test_must_be_empty status &&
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
		git status --short >../status &&
		git fetch -q origin next &&
		GIT_DIR="$TRASH_W/$gitdir" git rev-parse FETCH_HEAD >../actual
	) &&
	test_must_be_empty status &&
	test_cmp expect actual
'

# parent -> child -> grandchild sources for a clone r<len> whose grandchild
# git directory r<len>/.git/modules/c/modules/<grand> has <len> characters.
make_nested_sources () {
	grand=$(repeat z $(($1 - ${#TRASH_W} - ${#1} - 26))) &&
	rm -rf p$1-src c$1-src g$1-src r$1 &&
	git init -q g$1-src &&
	test_commit -C g$1-src grand &&
	git init -q c$1-src &&
	git -C c$1-src submodule add -q ../g$1-src "$grand" &&
	git -C c$1-src commit -qm grand &&
	git init -q p$1-src &&
	git -C p$1-src submodule add -q ../c$1-src c &&
	git -C p$1-src commit -qm child &&
	test "$(printf "%s/r%s/.git/modules/c/modules/%s" \
		"$TRASH_W" $1 "$grand" | wc -c)" = $1
}

# What Textil does in the grandchild after the clone (#9367): select every
# submodule added later, then fetch.
for len in 221 251
do
	test_expect_success "recursive clone: $len-character grandchild git directory" '
		make_nested_sources $len &&
		git clone -q --recurse-submodules p$len-src r$len &&
		(
			cd r$len/c/"$grand" &&
			git config --add submodule.active . &&
			git fetch -q &&
			git rev-parse HEAD >actual &&
			git -C ../../../g$len-src rev-parse HEAD >expect &&
			test_cmp expect actual
		)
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

for len in 229 251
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

# From 252 characters on, "<gitdir>/objects" exceeds MAX_PATH while the
# setup runs, before core.longpaths is read. Git says the path is too long.
for len in 252 300
do
	test_expect_success "$len-character git directory: path too long" '
		gitdir=$(long_gitdir $len) &&
		make_long_repo $len "$gitdir" $len &&
		test_must_fail git -C w$len status 2>err &&
		test_grep -Fx "fatal: gitfile points to a git directory whose path is too long: $TRASH_W/w$len/.git" err &&
		test_must_fail env GIT_DIR="$TRASH_W/$gitdir" git -C w$len status 2>err &&
		test_grep -Fx "fatal: git directory path is too long: '\''$TRASH_W/$gitdir'\''" err
	'
done

test_expect_success 'recursive clone: 252-character grandchild git directory' '
	make_nested_sources 252 &&
	test_must_fail git clone -q --recurse-submodules p252-src r252 2>err &&
	test_grep -Fx "fatal: gitfile points to a git directory whose path is too long: .git" err
'

# Only the git directory, not $GIT_OBJECT_DIRECTORY (e.g. the quarantine
# directory receive-pack hands to its children), is named as too long.
test_expect_success 'a long $GIT_OBJECT_DIRECTORY is not a long git directory' '
	objdir="$TRASH_W/$(repeat o 150)/$(repeat o 150)" &&
	test_must_fail env GIT_DIR=seed/.git GIT_OBJECT_DIRECTORY="$objdir" \
		git rev-parse HEAD 2>err &&
	test_grep -Fx "fatal: not a git repository: '\''seed/.git'\''" err
'

# A linked worktree whose .git still names the old place of a moved git
# directory, by a path too long to open, is repaired like any other stale
# link (core.longpaths=false: with it, the old path is merely missing).
test_expect_success 'worktree repair: .git names a moved git directory by a too long path' '
	git init -q mainwt &&
	test_commit -C mainwt one &&
	git -C mainwt worktree add -q ../linked &&
	old="$TRASH_W/$(repeat o $((240 - ${#TRASH_W})))/mainwt/.git/worktrees/linked" &&
	test $(printf "%s" "$old" | wc -c) = 270 &&
	echo "gitdir: $old" >linked/.git &&
	git -C mainwt -c core.longpaths=false worktree repair ../linked &&
	test_grep "/mainwt/.git/worktrees/linked\$" linked/.git &&
	test_grep ! -F "$old" linked/.git &&
	git -C linked rev-parse HEAD
'

test_done
