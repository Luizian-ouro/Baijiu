#!/bin/bash
# scripts/signing-roots.py and scripts/fetch-signing-roots.sh, with fixture
# certificates and no network: building a store and its date properties,
# malformed lists, missing hashes, the content stamp and stale-store cleanup of
# the fetch step, and fetching the roots without addons through fetch-sources.sh.
top=$(cd "$(dirname "$0")/.." && pwd)
roots=$top/scripts/signing-roots.py
fetch=$top/scripts/fetch-signing-roots.sh
status=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

check() {	# name command...
	local name=$1 out

	shift
	if out=$("$@" 2>&1); then
		echo "PASS $name"
	else
		echo "FAIL $name (status $?)"
		echo "$out" | tail -n 20 | sed 's/^/     /'
		status=1
	fi
}

command -v python3 >/dev/null 2>&1 || {
	echo "python3 is needed" >&2
	exit 2
}
[ -x "$fetch" ] || { echo "no $fetch" >&2; exit 2; }

check "scripts/fetch-sources.sh parses" sh -n "$top/scripts/fetch-sources.sh"
check "scripts/fetch-signing-roots.sh parses" sh -n "$fetch"
check "scripts/signing-roots.py parses" python3 -c \
	'import ast, sys; ast.parse(open(sys.argv[1], encoding="utf-8").read())' "$roots"
check "fetch-sources.sh calls the signing-roots helper" grep -q \
	'fetch-signing-roots\.sh' "$top/scripts/fetch-sources.sh"
check "and does so outside the LSW_NO_ADDONS guard" awk '
	/^if \[ -z "\$LSW_NO_ADDONS" \]; then$/ { in_addons = 1; next }
	in_addons && /^fi$/ { in_addons = 0; next }
	!in_addons && /fetch-signing-roots\.sh/ { found = 1 }
	END { exit !found }' "$top/scripts/fetch-sources.sh"
check "tests/win/run.sh includes the signing test by default" python3 - \
	"$top/tests/win/run.sh" <<'EOF'
import re, sys
text = open(sys.argv[1], encoding='utf-8').read()
m = re.search(r'tests=\$\{\*:-([^}]*)\}', text)
assert m and 'signing' in m.group(1).split(), m.group(1) if m else 'no default list'
EOF
check "the nightly CI drivers suite includes the signing test" python3 - \
	"$top/.github/workflows/ci.yml" <<'EOF'
import re, sys
text = open(sys.argv[1], encoding='utf-8').read()
m = re.search(r'\{"name": "drivers", "tests": "([^"]*)"', text)
assert m, 'the drivers suite is not in ci.yml'
assert 'signing' in m.group(1).split(), m.group(1)
EOF

python3 - "$tmp" <<'EOF'
import base64, csv, hashlib, pathlib, sys

d = pathlib.Path(sys.argv[1])

def cert(tag):
    return b'fixture certificate for ' + tag.encode()

def pem(tag):
    return ('-----BEGIN CERTIFICATE-----\n' + base64.b64encode(cert(tag)).decode()
            + '\n-----END CERTIFICATE-----')

def sha(tag):
    return hashlib.sha256(cert(tag)).hexdigest().upper()

a, b = sha('a'), sha('b')
(d / 'cert.csv').write_text('', encoding='utf-8')
with open(d / 'cert.csv', 'w', newline='', encoding='utf-8') as f:
    w = csv.writer(f)
    w.writerow(['name', 'certificate'])
    w.writerow(['root a', pem('a')])
(d / 'list-ok.txt').write_text(
    f'{a} code<2020-01-01 time<2021-01-01  # Root A\n', encoding='utf-8')
(d / 'list-missing.txt').write_text(
    f'{a} code time  # Root A\n{b} time  # Root B absent\n', encoding='utf-8')
(d / 'list-none.txt').write_text(f'{b} code  # Root B absent\n', encoding='utf-8')
(d / 'list-badhash.txt').write_text(f'{a[:-1]} code  # short hash\n', encoding='utf-8')
(d / 'list-baddate.txt').write_text(f'{a} code<2020-99-99  # bad date\n', encoding='utf-8')
(d / 'missing.sha').write_text(b, encoding='utf-8')
EOF

out=$tmp/out.sst
got=$(python3 -I "$roots" build "$tmp/list-ok.txt" "$out" "$tmp/cert.csv" 2>"$tmp/err")
rc=$?
check "a valid list builds a store" test "$rc" = 0
check "and reports one of one roots" test "$got" = "$out: 1 of 1 roots"
check "without a warning" test ! -s "$tmp/err"
check "the store is atomic and complete" test -s "$out" -a ! -e "$out.new"
check "the store has the certificate and property order" python3 - "$out" <<'EOF'
import datetime, struct, sys
data = open(sys.argv[1], 'rb').read()
cert = b'fixture certificate for a'
assert data.startswith(b'\0\0\0\0CERT'), data[:12]
assert data.endswith(b'\0' * 12), data[-12:]
pid, typ, length = struct.unpack_from('<III', data, 8)
assert (pid, typ, length) == (32, 1, len(cert)), (pid, typ, length)
assert data[20:20 + length] == cert
pos = 20 + length
ids = []
while pos < len(data) - 12:
    pid, typ, length = struct.unpack_from('<III', data, pos)
    ids.append(pid)
    if pid == 126:
        value = struct.unpack_from('<Q', data, pos + 12)[0]
        days = (datetime.date(2020, 1, 1) - datetime.date(1601, 1, 1)).days
        assert value == days * 86400 * 10**7, value
    pos += 12 + length
assert ids == [127, 126, 9], ids
EOF

missing=$(cat "$tmp/missing.sha")
out2=$tmp/out2.sst
got=$(python3 -I "$roots" build "$tmp/list-missing.txt" "$out2" "$tmp/cert.csv" 2>"$tmp/err")
rc=$?
check "a missing certificate still builds from the others" test "$rc" = 0
check "and reports one of two roots" test "$got" = "$out2: 1 of 2 roots"
check "and warns which certificate is missing" grep -qF \
	"warning: the CCADB has no certificate $missing (Root B absent), programs signed below it will not be trusted" \
	"$tmp/err"
check "the missing root is not in the store" python3 - "$out2" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read()
assert b'fixture certificate for a' in data
assert b'fixture certificate for b' not in data
EOF

out3=$tmp/out3.sst
python3 -I "$roots" build "$tmp/list-none.txt" "$out3" "$tmp/cert.csv" >"$tmp/out" 2>"$tmp/err"
rc=$?
check "a list with no certificate in the CSV fails" test "$rc" != 0
check "and says none was found" grep -q 'none of the certificates is in' "$tmp/err"
check "without creating a store" test ! -e "$out3"

printf 'previous store\n' > "$tmp/bad-out"
python3 -I "$roots" build "$tmp/list-badhash.txt" "$tmp/bad-out" "$tmp/cert.csv" >"$tmp/out" 2>"$tmp/err"
rc=$?
check "a malformed hash fails" test "$rc" != 0
check "and names the line" grep -q "can't read this line" "$tmp/err"
check "and leaves an existing store untouched" grep -qx 'previous store' "$tmp/bad-out"

python3 -I "$roots" build "$tmp/list-baddate.txt" "$tmp/bad-out" "$tmp/cert.csv" >"$tmp/out" 2>"$tmp/err"
rc=$?
check "a malformed date fails" test "$rc" != 0
check "and names the line too" grep -q "can't read this line" "$tmp/err"

# Offline: curl fails, the fetch step warns and succeeds without a store.
mkdir -p "$tmp/bin-offline" "$tmp/src-offline"
cat > "$tmp/bin-offline/curl" <<'EOF'
#!/bin/sh
: > "$LSW_TEST_CURL"
exit 7
EOF
chmod 755 "$tmp/bin-offline/curl"
curl_mark=$tmp/curl-called
out=$(PATH="$tmp/bin-offline:$PATH" LSW_SRC="$tmp/src-offline" \
	LSW_TEST_CURL="$curl_mark" "$fetch" 2>"$tmp/err")
rc=$?
check "the fetch step succeeds when curl cannot download" test "$rc" = 0
check "it warns that signed programs will be untrusted" grep -qF \
	"warning: no list of roots for signed programs, many will count as untrusted" "$tmp/err"
check "and leaves no store behind" test ! -e "$tmp/src-offline/dl/signing-roots.sst"
check "nor a stamp" test ! -e "$tmp/src-offline/dl/signing-roots.sst.sha256"
check "after trying curl" test -e "$curl_mark"
check "and leaves no temporary directory" sh -c \
	'! find "$1" -maxdepth 1 -name ".signing-roots.*" | grep .' \
	sh "$tmp/src-offline/dl"

# A stale store is removed when the refresh fails, even if its mtime is newer
# than the list: the stamp of the list no longer matches.
mkdir -p "$tmp/src-stale/dl"
printf 'stale store\n' > "$tmp/src-stale/dl/signing-roots.sst"
printf 'old list hash\n' > "$tmp/src-stale/dl/signing-roots.sst.sha256"
python3 - "$top/scripts/signing-roots.txt" "$tmp/src-stale/dl/signing-roots.sst" <<'EOF'
import os, sys
st = os.stat(sys.argv[1])
os.utime(sys.argv[2], (st.st_atime, st.st_mtime + 10))
EOF
curl_mark_stale=$tmp/curl-called-stale
out=$(PATH="$tmp/bin-offline:$PATH" LSW_SRC="$tmp/src-stale" \
	LSW_TEST_CURL="$curl_mark_stale" "$fetch" 2>"$tmp/err")
rc=$?
check "a failed refresh still succeeds after warning" test "$rc" = 0
check "it warns that signed programs will be untrusted" grep -qF \
	"warning: no list of roots for signed programs, many will count as untrusted" "$tmp/err"
check "and warns that the outdated store was removed" grep -qF \
	"warning: removed the outdated list of roots for signed programs" "$tmp/err"
check "and removes the stale store" test ! -e "$tmp/src-stale/dl/signing-roots.sst"
check "and its stamp" test ! -e "$tmp/src-stale/dl/signing-roots.sst.sha256"
check "after trying curl for the stale store" test -e "$curl_mark_stale"
check "and leaves no temporary directory" sh -c \
	'! find "$1" -maxdepth 1 -name ".signing-roots.*" | grep .' \
	sh "$tmp/src-stale/dl"

# A store whose stamp matches the list is kept without asking the network,
# even when its mtime is older than the list.
mkdir -p "$tmp/src-fresh/dl"
printf 'fresh store\n' > "$tmp/src-fresh/dl/signing-roots.sst"
python3 - "$top/scripts/signing-roots.txt" "$tmp/src-fresh/dl/signing-roots.sst" <<'EOF'
import hashlib, os, sys
with open(sys.argv[1], 'rb') as f:
    digest = hashlib.sha256(f.read()).hexdigest()
with open(sys.argv[2] + '.sha256', 'w', encoding='utf-8') as f:
    f.write(digest + '\n')
st = os.stat(sys.argv[1])
os.utime(sys.argv[2], (st.st_atime, st.st_mtime - 10))
EOF
check "the fixture fresh store is older than the list" test \
	"$tmp/src-fresh/dl/signing-roots.sst" -ot "$top/scripts/signing-roots.txt"
curl_mark2=$tmp/curl-called-again
out=$(PATH="$tmp/bin-offline:$PATH" LSW_SRC="$tmp/src-fresh" \
	LSW_TEST_CURL="$curl_mark2" "$fetch" 2>"$tmp/err")
rc=$?
check "a matching stamp needs no download" test "$rc" = 0
check "and it is not replaced" grep -qx 'fresh store' "$tmp/src-fresh/dl/signing-roots.sst"
check "without calling curl" test ! -e "$curl_mark2"
check "and without a warning" test ! -s "$tmp/err"

# The helper builds a store when the certificates can be downloaded, also with
# LSW_NO_ADDONS set, and replaces a stale one atomically with its stamp.
mkdir -p "$tmp/repo/scripts" "$tmp/bin-build" "$tmp/src-build/dl"
cp "$fetch" "$roots" "$top/scripts/versions.sh" "$tmp/repo/scripts/"
printf '0.0.0\n' > "$tmp/repo/VERSION"
cp "$tmp/list-ok.txt" "$tmp/repo/scripts/signing-roots.txt"
printf 'stale store\n' > "$tmp/src-build/dl/signing-roots.sst"
printf 'old list hash\n' > "$tmp/src-build/dl/signing-roots.sst.sha256"
cat > "$tmp/bin-build/curl" <<'EOF'
#!/bin/sh
out=
while [ $# -gt 0 ]; do
	case $1 in
	-o) out=$2; shift 2 ;;
	*) shift ;;
	esac
done
[ -n "$out" ] || exit 2
cp "$LSW_TEST_CSV" "$out"
EOF
chmod 755 "$tmp/bin-build/curl"
out=$(PATH="$tmp/bin-build:$PATH" LSW_NO_ADDONS=1 LSW_SRC="$tmp/src-build" \
	LSW_TEST_CSV="$tmp/cert.csv" "$tmp/repo/scripts/fetch-signing-roots.sh" 2>"$tmp/err")
rc=$?
check "the fetch step builds a store from the downloaded CSVs" test "$rc" = 0
check "even with LSW_NO_ADDONS set" test -s "$tmp/src-build/dl/signing-roots.sst"
check "and replaces the stale store" sh -c \
	'! grep -aq "stale store" "$1"' sh "$tmp/src-build/dl/signing-roots.sst"
check "and stamps the hash of the list" test \
	"$(cat "$tmp/src-build/dl/signing-roots.sst.sha256")" = \
	"$(sha256sum "$tmp/repo/scripts/signing-roots.txt" | cut -d' ' -f1)"
check "without leaving a temporary directory or .new file" sh -c \
	'! find "$1" -maxdepth 1 \( -name ".signing-roots.*" -o -name "*.new" \) | grep .' \
	sh "$tmp/src-build/dl"
check "and reports one of one roots" sh -c \
	'case "$1" in *": 1 of 1 roots"*) exit 0 ;; esac; exit 1' sh "$out"

# A failed build after a good download also removes a stale store and stamp.
mkdir -p "$tmp/repo-none/scripts" "$tmp/src-none/dl"
cp "$fetch" "$roots" "$top/scripts/versions.sh" "$tmp/repo-none/scripts/"
printf '0.0.0\n' > "$tmp/repo-none/VERSION"
cp "$tmp/list-none.txt" "$tmp/repo-none/scripts/signing-roots.txt"
printf 'stale store\n' > "$tmp/src-none/dl/signing-roots.sst"
printf 'old list hash\n' > "$tmp/src-none/dl/signing-roots.sst.sha256"
out=$(PATH="$tmp/bin-build:$PATH" LSW_SRC="$tmp/src-none" \
	LSW_TEST_CSV="$tmp/cert.csv" "$tmp/repo-none/scripts/fetch-signing-roots.sh" 2>"$tmp/err")
rc=$?
check "a failed build succeeds after warning" test "$rc" = 0
check "and removes the stale store and stamp" test \
	! -e "$tmp/src-none/dl/signing-roots.sst" -a \
	! -e "$tmp/src-none/dl/signing-roots.sst.sha256"
check "and warns that signed programs will be untrusted" grep -qF \
	"warning: no list of roots for signed programs, many will count as untrusted" "$tmp/err"

# fetch-sources.sh fetches and builds the roots with LSW_NO_ADDONS=1, before it
# gets to the sources; git fails there, so no source is fetched here.
mkdir -p "$tmp/repo-fetched/scripts" "$tmp/bin-fetched" "$tmp/src-fetched"
cp "$top/scripts/fetch-sources.sh" "$fetch" "$roots" "$top/scripts/versions.sh" \
	"$tmp/repo-fetched/scripts/"
printf '0.0.0\n' > "$tmp/repo-fetched/VERSION"
cp "$tmp/list-ok.txt" "$tmp/repo-fetched/scripts/signing-roots.txt"
cp "$tmp/bin-build/curl" "$tmp/bin-fetched/curl"
cat > "$tmp/bin-fetched/git" <<'EOF'
#!/bin/sh
exit 1
EOF
chmod 755 "$tmp/bin-fetched/curl" "$tmp/bin-fetched/git"
out=$(PATH="$tmp/bin-fetched:$PATH" LSW_NO_ADDONS=1 LSW_SRC="$tmp/src-fetched" \
	LSW_TEST_CSV="$tmp/cert.csv" "$tmp/repo-fetched/scripts/fetch-sources.sh" 2>"$tmp/err")
rc=$?
check "fetch-sources.sh builds the roots with LSW_NO_ADDONS" test \
	-s "$tmp/src-fetched/dl/signing-roots.sst"
check "before the source fetch stops" test "$rc" != 0 -a \
	"$(cat "$tmp/src-fetched/dl/signing-roots.sst.sha256")" = \
	"$(sha256sum "$tmp/repo-fetched/scripts/signing-roots.txt" | cut -d' ' -f1)"
check "and reports one of one roots" sh -c \
	'case "$1" in *": 1 of 1 roots"*) exit 0 ;; esac; exit 1' sh "$out"

check "install-user removes old copies, installs the store and licence, but not the stamp" \
	python3 - "$top/scripts/install-user.sh" <<'EOF'
import sys
lines = open(sys.argv[1], encoding='utf-8').read().splitlines()
remove = 'rm -f "$root/share/wine/signing-roots.sst" "$root/share/wine/LICENSE.signing-roots"'
store = '\tinstall -m 644 "$SRC/dl/signing-roots.sst" "$root/share/wine/"'
licence = '\tinstall -m 644 "$top/scripts/CDLA-Permissive-2.0.txt" "$root/share/wine/LICENSE.signing-roots"'
for line in (remove, store, licence):
    assert lines.count(line) == 1, f'missing or duplicate line: {line!r}'
assert lines.index(remove) < lines.index(store) < lines.index(licence)
assert not any('signing-roots.sst.sha256' in line for line in lines)
EOF

# The portable bundle copies the CDLA licence only when the store is there,
# and its README says so conditionally.
version=$(cat "$top/VERSION")
stage=$tmp/stage
mkdir -p "$stage/bin" "$stage/share/wine"
printf '#!/bin/sh\nexit 0\n' > "$stage/bin/bju"
chmod 755 "$stage/bin/bju"
printf 'store\n' > "$stage/share/wine/signing-roots.sst"
cp "$top/scripts/CDLA-Permissive-2.0.txt" "$stage/share/wine/LICENSE.signing-roots"
"$top/scripts/package-portable.sh" --stage "$stage" --out "$tmp/bundle" --no-tar \
	>"$tmp/bundle.log" 2>&1
rc=$?
check "the portable bundle with a store is made" test "$rc" = 0
check "and carries the signing-roots licence" test -f \
	"$tmp/bundle/baijiu-$version/LICENSES/LICENSE.signing-roots"
check "and names its source" grep -q '^Signing roots: https://www\.ccadb\.org (CDLA-Permissive-2\.0)$' \
	"$tmp/bundle/baijiu-$version/LICENSES/SOURCES.txt"
rm -f "$stage/share/wine/signing-roots.sst" "$stage/share/wine/LICENSE.signing-roots"
rm -rf "$tmp/bundle"
"$top/scripts/package-portable.sh" --stage "$stage" --out "$tmp/bundle" --no-tar \
	>"$tmp/bundle.log" 2>&1
rc=$?
check "the portable bundle without a store is made" test "$rc" = 0
check "and has no signing-roots licence" test ! -e \
	"$tmp/bundle/baijiu-$version/LICENSES/LICENSE.signing-roots"
check "nor a signing-roots source line" sh -c \
	'! grep -q "^Signing roots:" "$1"' sh \
	"$tmp/bundle/baijiu-$version/LICENSES/SOURCES.txt"
check "the README only promises the licence when the store is included" grep -q \
	'When this bundle includes the signing-roots' "$tmp/bundle/baijiu-$version/README"

exit $status
