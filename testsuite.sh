#!/bin/sh

ABDUCO="./abduco"
# set detach key explicitly in case it was changed in config.h
ABDUCO_OPTS="-e ^\\"

[ ! -z "$1" ] && ABDUCO="$1"
[ ! -x "$ABDUCO" ] && echo "usage: $0 /path/to/abduco" && exit 1

TESTS_OK=0
TESTS_RUN=0

detach() {
	sleep 1
	printf ""
}

dvtm_cmd() {
	printf "$1\n"
	sleep 1
}

dvtm_session() {
	sleep 1
	dvtm_cmd 'c'
	dvtm_cmd 'c'
	dvtm_cmd 'c'
	sleep 1
	dvtm_cmd ' '
	dvtm_cmd ' '
	dvtm_cmd ' '
	sleep 1
	dvtm_cmd 'qq'
}

expected_abduco_prolog() {
	printf "[?1049h[H"
}

# $1 => session-name, $2 => exit status
expected_abduco_epilog() {
	echo "[?25h[?1049labduco: $1: session terminated with exit status $2"
}

# $1 => session-name, $2 => cmd to run
expected_abduco_attached_output() {
	expected_abduco_prolog
	$2
	expected_abduco_epilog "$1" $?
}

# $1 => session-name, $2 => cmd to run
expected_abduco_detached_output() {
	expected_abduco_prolog
	$2 >/dev/null 2>&1
	expected_abduco_epilog "$1" $?
}

check_environment() {
	[ "`$ABDUCO | wc -l`" -gt 1 ] && echo Abduco session exists && exit 1;
	pgrep abduco && echo Abduco process exists && exit 1;
	return 0;
}

test_non_existing_command() {
	check_environment || return 1;
	$ABDUCO -c test ./non-existing-command >/dev/null 2>&1
	check_environment || return 1;
}

# $1 => session-name, $2 => command to execute
run_test_attached() {
	check_environment || return 1;

	local name="$1"
	local cmd="$2"
	local output="$name.out"
	local output_expected="$name.expected"

	TESTS_RUN=$((TESTS_RUN + 1))
	echo -n "Running test attached: $name "
	expected_abduco_attached_output "$name" "$cmd" > "$output_expected" 2>&1

	if $ABDUCO -c "$name" $cmd 2>&1 | sed 's/.$//' > "$output" && sleep 1 &&
	   diff -u "$output_expected" "$output" && check_environment; then
		rm "$output" "$output_expected"
		TESTS_OK=$((TESTS_OK + 1))
		echo "OK"
		return 0
	else
		echo "FAIL"
		return 1
	fi
}

# $1 => session-name, $2 => command to execute
run_test_detached() {
	check_environment || return 1;

	local name="$1"
	local cmd="$2"
	local output="$name.out"
	local output_expected="$name.expected"

	TESTS_RUN=$((TESTS_RUN + 1))
	echo -n "Running test detached: $name "
	expected_abduco_detached_output "$name" "$cmd" > "$output_expected" 2>&1

	if $ABDUCO -n "$name" $cmd >/dev/null 2>&1 && sleep 1 &&
	   $ABDUCO -a "$name" 2>&1 | sed 's/.$//' > "$output" &&
	   diff -u "$output_expected" "$output" && check_environment; then
		rm "$output" "$output_expected"
		TESTS_OK=$((TESTS_OK + 1))
		echo "OK"
		return 0
	else
		echo "FAIL"
		return 1
	fi
}

# $1 => session-name, $2 => command to execute
run_test_attached_detached() {
	check_environment || return 1;

	local name="$1"
	local cmd="$2"
	local output="$name.out"
	local output_expected="$name.expected"

	TESTS_RUN=$((TESTS_RUN + 1))
	echo -n "Running test: $name "
	$cmd >/dev/null 2>&1
	expected_abduco_epilog "$name" $? > "$output_expected" 2>&1

	if detach | $ABDUCO $ABDUCO_OPTS -c "$name" $cmd >/dev/null 2>&1 && sleep 3 &&
	   $ABDUCO -a "$name" 2>&1 | tail -1 | sed 's/.$//' > "$output" &&
	   diff -u "$output_expected" "$output" && check_environment; then
		rm "$output" "$output_expected"
		TESTS_OK=$((TESTS_OK + 1))
		echo "OK"
		return 0
	else
		echo "FAIL"
		return 1
	fi
}

run_test_dvtm() {
	echo -n "Running dvtm test: "
	if ! which dvtm >/dev/null 2>&1; then
		echo "SKIPPED"
		return 0;
	fi

	TESTS_RUN=$((TESTS_RUN + 1))
	local name="dvtm"
	local output="$name.out"
	local output_expected="$name.expected"

	: > "$output_expected"
	if dvtm_session | $ABDUCO -c "$name" > "$output" 2>&1 &&
	   diff -u "$output_expected" "$output" && check_environment; then
		rm "$output" "$output_expected"
		TESTS_OK=$((TESTS_OK + 1))
		echo "OK"
		return 0
	else
		echo "FAIL"
		return 1
	fi
}

# Tall repaint (-R). A program logs each size it is given and, like the
# programs -R is for, redraws as many of its lines as fit on SIGWINCH. A pty
# client attaches at the session's 80x25, resizes, and records what reaches it.

cat > repaint.sh <<-'EOT'
	#!/bin/sh
	# usage: repaint.sh lines sizelog [alt]
	[ "$3" = alt ] && printf '\033[?1049h'
	paint() {
		set -- $(stty size)
		echo "$1 $2" >> "$SIZELOG"
		printf '\033[H'
		i=$(( LINES - $1 + 2 )); [ $i -lt 1 ] && i=1
		while [ $i -le $LINES ]; do printf '\033[2Kline %d\r\n' $i; i=$((i+1)); done
	}
	LINES=$1 SIZELOG=$2
	: > "$SIZELOG"
	trap paint WINCH
	while :; do sleep 0.05; done
EOT
chmod +x repaint.sh

cat > pty-client.py <<'EOT'
import fcntl, os, pty, select, signal, struct, sys, termios, time
# usage: pty-client.py out rows2 cols2 abduco args...
out, rows2, cols2, cmd = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4:]
pid, fd = pty.fork()
if pid == 0:
    os.execv(cmd[0], cmd)
def size(rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    os.kill(pid, signal.SIGWINCH)
size(25, 80)  # a session made without a terminal starts at 80x25
buf, start, resized = b"", time.time(), False
while time.time() - start < 3.5:
    if not resized and time.time() - start > 1:
        size(rows2, cols2)
        resized = True
    if select.select([fd], [], [], 0.05)[0]:
        try:
            buf += os.read(fd, 65536)
        except OSError:
            break
os.write(fd, b"\x1c")
time.sleep(0.3)
open(out, "wb").write(buf)
EOT

# $1 => name, $2 => -R option or "", $3 => program lines, $4 => "alt" or "",
# $5 => rows cols after the resize, $6 => tall size expected (or "none"),
# $7 => "clear" or "keep"
run_test_reflow() {
	TESTS_RUN=$((TESTS_RUN + 1))
	echo -n "Running reflow test: $1 "
	local log="$1.sizes" out="$1.out"
	$ABDUCO -n $2 "$1" ./repaint.sh "$3" "$log" $4 >/dev/null 2>&1 && sleep 0.5 &&
	python3 pty-client.py "$out" $5 $ABDUCO -a -s "$1" 2>/dev/null
	$ABDUCO -k "$1" >/dev/null 2>&1
	local ok=true
	# the program must have reached the size after the resize
	[ -s "$log" ] && tail -1 "$log" | grep -q "^$5\$" || ok=false
	if [ "$6" = none ]; then
		grep -q -v -e '^25 80$' -e "^$5\$" "$log" && ok=false
	else
		grep -q "^$6\$" "$log" && tail -1 "$log" | grep -q "^$5\$" || ok=false
	fi
	local cleared=keep
	grep -q "$(printf '\033\\[3J')" "$out" && cleared=clear
	[ "$cleared" = "$7" ] || ok=false
	if $ok; then
		rm -f "$log" "$out"
		TESTS_OK=$((TESTS_OK + 1))
		echo "OK"
	else
		echo "FAIL (sizes: $(tr '\n' ',' < "$log") scrollback: $cleared)"
	fi
}

run_reflow_tests() {
	if ! which python3 >/dev/null 2>&1; then
		echo "Running reflow tests: SKIPPED"
		return 0
	fi
	run_test_reflow reflow-fits     "-R 100"       30  "" "24 60" "100 60" clear
	run_test_reflow reflow-overflow "-R 100"       300 "" "24 60" "100 60" keep
	run_test_reflow reflow-never    "-R 100:never" 30  "" "24 60" "100 60" keep
	run_test_reflow reflow-off      ""             30  "" "24 60" none     keep
	run_test_reflow reflow-height   "-R 100"       30  "" "40 80" none     keep
	run_test_reflow reflow-alt      "-R 100"       30  alt "24 60" none    keep
}

test_non_existing_command || echo "Execution of non existing command FAILED"

run_test_attached "awk" "awk 'BEGIN {for(i=1;i<=1000;i++) print i}'"
run_test_detached "awk" "awk 'BEGIN {for(i=1;i<=1000;i++) print i}'"

run_test_attached "false" "false"
run_test_detached "false" "false"

run_test_attached "true" "true"
run_test_detached "true" "true"

cat > exit-status.sh <<-EOT
	#!/bin/sh
	exit 42
EOT
chmod +x exit-status.sh

run_test_attached "exit-status" "./exit-status.sh"
run_test_detached "exit-status" "./exit-status.sh"

rm ./exit-status.sh

cat > long-running.sh <<-EOT
	#!/bin/sh
	echo Start
	date
	sleep 3
	echo Hello World
	sleep 3
	echo End
	date
	exit 1
EOT
chmod +x long-running.sh

run_test_attached_detached "attach-detach" "./long-running.sh"

rm ./long-running.sh

run_test_dvtm

run_reflow_tests
rm -f ./repaint.sh ./pty-client.py

[ $TESTS_OK -eq $TESTS_RUN ]
