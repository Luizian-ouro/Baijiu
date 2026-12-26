# Run by the shell of Git for Windows, which is built on Cygwin's fork():
# every pipe and subshell here copies a process.
fails=0
expect() {	# what, value, expected value
	if [ "$2" != "$3" ]; then
		echo "FAIL $1: '$2' instead of '$3'"
		fails=$((fails + 1))
	fi
}

expect "pipe" "$(printf 'c\nb\na\n' | sort | head -1)" a
(exit 7)
expect "subshell status" $? 7
for i in 1 2 3; do echo "line $i"; done > out.txt
expect "file from a loop" "$(grep -c line out.txt)" 3
expect "three programs" "$(echo hello | sed 's/h/J/' | cat)" Jello
(exit 5) &
wait $!
expect "background process" $? 5
got=no
trap 'got=yes' TERM
kill -TERM $$
expect "signal" $got yes
n=0
while [ $n -lt 20 ]; do n=$(($(echo $n) + 1)); done
expect "20 forks" $n 20

rm -rf repo
git init -q repo && cd repo || exit 1
for i in 1 2 3; do
	echo "$i" >> file.txt
	git add file.txt
	git -c user.name=test -c user.email=test@example.com commit -q -m "change $i"
done
expect "git log" "$(git log --format=%s | tr '\n' ' ')" "change 3 change 2 change 1 "
expect "git diff" "$(git diff HEAD~2 | grep -c '^+[0-9]')" 2
git clone -q . ../clone.$$
expect "git clone" "$(cd ../clone.$$ && git rev-parse HEAD)" "$(git rev-parse HEAD)"
expect "git fsck" "$(git fsck 2>&1)" ""
cd ..
echo "$(uname -s): $fails failures"
