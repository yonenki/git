#!/bin/sh

test_description="test fetching through http proxy"

. ./test-lib.sh

# libcurl 8.24.0 removed NTLM. Older builds may still support it.
test_lazy_prereq LIBCURL_WITHOUT_NTLM '
	build_option libcurl |
	awk -F. '\''($1 > 8 || ($1 == 8 && $2 >= 24)) { removed = 1 }
		END { exit !removed }'\''
'

test_set_port PROXY_PORT

test_expect_success LIBCURL_WITHOUT_NTLM 'unsupported explicit NTLM proxy auth fails before connecting' '
	test_expect_code 128 env GIT_TRACE_CURL=1 no_proxy= NO_PROXY= \
		git -c "http.proxy=http://proxuser:proxpass@127.0.0.1:$PROXY_PORT" \
		-c http.proxyAuthMethod=ntlm ls-remote http://example.invalid/repo.git 2>err &&
	test_grep "proxy authentication method '\''ntlm'\'' is not supported by this libcurl" err &&
	test_grep ! "== Info:.*Trying" err &&
	test_grep ! "Proxy-Authorization:" err
'

test_expect_success LIBCURL_WITHOUT_NTLM 'NTLM proxy auth does not block a direct connection' '
	(
		sane_unset http_proxy HTTP_PROXY all_proxy ALL_PROXY &&
		test_must_fail env GIT_TRACE_CURL=1 git -c http.proxyAuthMethod=ntlm \
			ls-remote "http://127.0.0.1:$PROXY_PORT/repo.git" 2>err
	) &&
	test_grep "== Info:.*Trying 127.0.0.1:$PROXY_PORT" err &&
	test_grep ! "proxy authentication method" err
'

test_expect_success LIBCURL_WITHOUT_NTLM 'NTLM proxy auth does not block a remote that disables the proxy' '
	test_must_fail env GIT_TRACE_CURL=1 git -c http.proxyAuthMethod=ntlm \
		-c "http.proxy=http://127.0.0.2:$PROXY_PORT" \
		-c "remote.direct.url=http://127.0.0.1:$PROXY_PORT/repo.git" \
		-c remote.direct.proxy= ls-remote direct 2>err &&
	test_grep "== Info:.*Trying 127.0.0.1:$PROXY_PORT" err &&
	test_grep ! "proxy authentication method" err
'

. "$TEST_DIRECTORY"/lib-httpd.sh

LIB_HTTPD_PROXY=1
start_httpd

test_expect_success 'setup repository' '
	test_commit foo &&
	git init --bare "$HTTPD_DOCUMENT_ROOT_PATH/repo.git" &&
	git push --mirror "$HTTPD_DOCUMENT_ROOT_PATH/repo.git"
'

setup_askpass_helper

# sanity check that our test setup is correctly using proxy
test_expect_success 'proxy requires password' '
	test_config_global http.proxy $HTTPD_DEST &&
	test_must_fail git clone $HTTPD_URL/smart/repo.git 2>err &&
	test_grep "error.*407" err
'

test_expect_success 'clone through proxy with auth' '
	test_when_finished "rm -rf clone" &&
	test_config_global http.proxy http://proxuser:proxpass@$HTTPD_DEST &&
	GIT_TRACE_CURL=$PWD/trace git clone $HTTPD_URL/smart/repo.git clone &&
	test_grep -i "Proxy-Authorization: Basic <redacted>" trace
'

test_expect_success 'clone can prompt for proxy password' '
	test_when_finished "rm -rf clone" &&
	test_config_global http.proxy http://proxuser@$HTTPD_DEST &&
	set_askpass nobody proxpass &&
	GIT_TRACE_CURL=$PWD/trace git clone $HTTPD_URL/smart/repo.git clone &&
	expect_askpass pass proxuser
'

start_socks() {
	mkfifo socks_output &&
	(
		"$PERL_PATH" "$TEST_DIRECTORY/socks4-proxy.pl" "$1" >socks_output &
		echo $! > "$TRASH_DIRECTORY/socks.pid"
	) &&
	read line <socks_output &&
	test "$line" = ready
}

# The %30 tests that the correct amount of percent-encoding is applied to the
# proxy string passed to curl.
# Use a short path for the socket to avoid exceeding the 108-character
# Unix domain socket limit when the trash directory path is long.
SOCKS_TMPDIR=$(mktemp -d)
SOCKS_SOCK="$SOCKS_TMPDIR/%30.sock"

test_lazy_prereq SOCKS_PROXY '
	test_have_prereq PERL &&
	start_socks "$SOCKS_SOCK"
'

test_atexit '
	test ! -e "$TRASH_DIRECTORY/socks.pid" ||
	kill "$(cat "$TRASH_DIRECTORY/socks.pid")"
	rm -rf "$SOCKS_TMPDIR"
'

# The below tests morally ought to be gated on a prerequisite that Git is
# linked with a libcurl that supports Unix socket paths for proxies (7.84 or
# later), but this is not easy to test right now. Instead, we || the tests with
# this function.
old_libcurl_error() {
	grep -Fx "fatal: libcurl 7.84 or later is required to support paths in proxy URLs" "$1"
}

test_expect_success SOCKS_PROXY 'clone via Unix socket' '
	test_when_finished "rm -rf clone" &&
	socks_proxy_url="socks4://localhost$(echo "$SOCKS_SOCK" | sed "s/%/%25/g")" &&
	test_config_global http.proxy "$socks_proxy_url" && {
		{
			GIT_TRACE_CURL=$PWD/trace \
			GIT_TRACE_CURL_COMPONENTS=socks \
			git clone "$HTTPD_URL/smart/repo.git" clone 2>err &&
			test_grep -i "SOCKS4 request granted" trace
		} ||
		old_libcurl_error err
	}
'

test_expect_success 'Unix socket requires socks*:' - <<\EOT
	test_must_fail git clone -c http.proxy=localhost/path https://example.com/repo.git 2>err && {
		test_grep -Fx "fatal: Invalid proxy URL 'localhost/path': only SOCKS proxies support paths" err ||
		old_libcurl_error err
	}
EOT

test_expect_success 'Unix socket requires localhost' - <<\EOT
	test_must_fail git clone -c http.proxy=socks4://127.0.0.1/path https://example.com/repo.git 2>err && {
		test_grep -Fx "fatal: Invalid proxy URL 'socks4://127.0.0.1/path': host must be localhost if a path is present" err ||
		old_libcurl_error err
	}
EOT

test_expect_success 'unknown proxy scheme is rejected' '
	test_must_fail git clone -c http.proxy=htpp://127.0.0.1 \
		https://example.com/repo.git 2>err &&
	test_grep "unsupported proxy scheme '\''htpp'\''" err
'

test_done
