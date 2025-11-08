#!/usr/bin/env bash
set -euo pipefail
SHELL_BIN=./shell

pass=0; fail=0
section(){ echo; echo "========== $* =========="; }
ok(){ echo "✅ PASS: $*"; ((pass++)); }
fail_case(){ echo "❌ FAIL: $*"; ((fail++)); }

# 小工具函数
eq(){ got="$1"; exp="$2"; name="$3"; [[ "$got" == "$exp" ]] && ok "$name" || { fail_case "$name"; echo "   got: $got"; echo "   exp: $exp"; }; }
has(){ out="$1"; pat="$2"; name="$3"; echo "$out" | grep -Eq "$pat" && ok "$name" || { fail_case "$name"; echo "   missing: $pat"; echo "$out"; }; }
lacks(){ out="$1"; pat="$2"; name="$3"; echo "$out" | grep -Eq "$pat" && { fail_case "$name"; echo "   unexpected: $pat"; echo "$out"; } || ok "$name"; }

run(){ printf "%s\n" "$1" | "$SHELL_BIN" -p; }

# ===============================
section "Rebuild"
make clean && make >/dev/null 2>&1 || { echo "Build failed"; exit 1; }
ok "make clean && make"

# ===============================
section "Fixtures"
printf '%s\n' a b c > abc.txt
printf '%s\n' L1 L2 L3 L4 L5 L6 L7 L8 L9 L10 > ten.txt
ok "fixtures ready"

# ===============================
section "PATH search"
tmpd="$(mktemp -d)"
cat > "$tmpd/x" <<'SH'
#!/bin/sh
echo PATHOK
SH
chmod +x "$tmpd/x"
out=$(PATH="$tmpd:$PATH" env -i PATH="$tmpd:/usr/bin:/bin" "$SHELL_BIN" -p <<'EOF'
x
exit
EOF
)
eq "$out" "PATHOK" "execvp finds program from PATH"
rm -rf "$tmpd"

# ===============================
section "Foreground & Errors"
eq "$(run "/bin/echo hi"$'\n'"exit")" "hi" "/bin/echo hi"
eq "$(run "echo hi"$'\n'"exit")" "hi" "PATH search with echo"
eq "$(run "nosuchcmd"$'\n'"exit")" "nosuchcmd: Command not found" "unknown command"

# ===============================
section "Pipelines"
eq "$(run "/usr/bin/printf '%s\n' a b c | /usr/bin/wc -l"$'\n'"exit")" "3" "printf lines | wc"
eq "$(run "/usr/bin/printf 'a\nb\nc\n' | /usr/bin/wc -l"$'\n'"exit")" "3" "printf literal | wc"
eq "$(run "/bin/cat ten.txt | /usr/bin/grep L1 | /usr/bin/wc -l"$'\n'"exit")" "1" "cat|grep|wc"
out=$(run "/usr/bin/yes | /usr/bin/head -n 5 | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "5" "yes|head -n 5|wc"
lacks "$out" "terminated by signal 13" "no SIGPIPE noise"
eq "$(run "/bin/echo a | nosuchcmd | /usr/bin/wc -l"$'\n'"exit")" "0" "bad cmd in pipeline"

# ===============================
section "Syntax errors (pipes)"
has "$(run "echo a |"$'\n'"exit")" "syntax error" "trailing pipe error"
has "$(run "| echo a"$'\n'"exit")" "syntax error" "leading pipe error"

# ===============================
section "Builtins: cd, jobs"
eq "$(run "cd /"$'\n'"pwd"$'\n'"exit")" "/" "cd / ; pwd"
has "$(run "cd ~"$'\n'"pwd"$'\n'"exit")" "^/" "cd ~ ; pwd absolute"
has "$(run "cd /no/such/dir"$'\n'"exit")" "cd: No such file or directory" "cd bad dir"

# ===============================
section "Background jobs"
out=$( "$SHELL_BIN" -p <<'EOF'
sleep 2 &
echo AFTER_BG
jobs
exit
EOF
)
has "$out" "AFTER_BG" "BG does not block"
has "$out" "^[0-9]+: sleep 2 &?$" "jobs shows bg job"

# ===============================
section "fg/bg basic"
out=$( "$SHELL_BIN" -p <<'EOF'
sleep 1 &
jobs
fg %1
echo FG_DONE
exit
EOF
)
has "$out" "FG_DONE" "fg %1 waited for job"

# ===============================
section "fg/bg errors"
has "$(run "bg %9999"$'\n'"exit")" "%9999: No such job" "bg invalid jid"
has "$(run "fg 424242"$'\n'"exit")" "No such process" "fg invalid pid"

# ===============================
section "Empty lines & exit"
eq "$( "$SHELL_BIN" -p <<'EOF'
    
     
exit
EOF
)" "" "blank lines ignored"
ok "exit exits cleanly"

# ===============================
section "Summary"
echo "PASS: $pass"
echo "FAIL: $fail"
((fail==0)) && echo "🎉 All auto tests passed" || echo "⚠️ Some tests failed"
#!/usr/bin/env bash
set -euo pipefail
SHELL_BIN=./shell

pass=0; fail=0
section(){ echo; echo "========== $* =========="; }
ok(){ echo "✅ PASS: $*"; ((pass++)); }
bad(){ echo "❌ FAIL: $*"; ((fail++)); }

eq(){ got="$1"; exp="$2"; name="$3"; [[ "$got" == "$exp" ]] && ok "$name" || { bad "$name"; echo "   got: $got"; echo "   exp: $exp"; }; }
has(){ out="$1"; pat="$2"; name="$3"; echo "$out" | grep -Eq "$pat" && ok "$name" || { bad "$name"; echo "   missing: $pat"; echo "$out"; }; }
lacks(){ out="$1"; pat="$2"; name="$3"; echo "$out" | grep -Eq "$pat" && { bad "$name"; echo "   unexpected: $pat"; echo "$out"; } || ok "$name"; }

run(){ printf "%s\n" "$1" | "$SHELL_BIN" -p; }

# --- 编译 ---
section "Build"
make clean && make >/dev/null 2>&1 || { echo "Build failed"; exit 1; }
ok "make clean && make"

# --- 准备数据 ---
section "Fixtures"
printf '%s\n' a b c > abc.txt
printf '%s\n' L1 L2 L3 L4 L5 L6 L7 L8 L9 L10 > ten.txt
ok "fixtures ready"

# 1) PATH 搜索（execvp 应用 PATH）
section "PATH search"
tmpd="$(mktemp -d)"
cat > "$tmpd/x" <<'SH'
#!/bin/sh
echo PATHOK
SH
chmod +x "$tmpd/x"
out=$(PATH="$tmpd:$PATH" env -i PATH="$tmpd:/usr/bin:/bin" "$SHELL_BIN" -p <<'EOF2'
x
exit
EOF2
)
eq "$out" "PATHOK" "execvp uses PATH to find 'x'"
rm -rf "$tmpd"

# 2) 前台外部命令 + 错误处理
section "Foreground & errors"
out=$(run "/bin/echo hi"$'\n'"exit")
eq "$out" "hi" "/bin/echo hi"

out=$(run "echo hi"$'\n'"exit")
eq "$out" "hi" "PATH search with 'echo'"

out=$(run "nosuchcmd"$'\n'"exit")
eq "$out" "nosuchcmd: Command not found" "unknown command prints error"

# 3) 管道（多段；中间出错；无 SIGPIPE 噪音）
section "Pipelines"
out=$(run "/usr/bin/printf '%s\n' a b c | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "3" "printf 3 lines | wc -l = 3"

out=$(run "/usr/bin/printf 'a\nb\nc\n' | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "3" "printf literal newlines | wc -l = 3"

out=$(run "/bin/cat ten.txt | /usr/bin/grep L1 | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "1" "cat|grep|wc"

out=$(run "/usr/bin/yes | /usr/bin/head -n 5 | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "5" "yes|head -n 5|wc -l"
lacks "$out" "terminated by signal 13" "no SIGPIPE noise in output"

out=$(run "/bin/echo a | nosuchcmd | /usr/bin/wc -l"$'\n'"exit")
eq "$out" "0" "bad cmd in the middle: downstream wc gets 0"

# 4) 语法错误（空段管道）
section "Syntax errors (pipes)"
out=$(run "echo a |"$'\n'"exit")
has "$out" "syntax error near unexpected token \`\\|'" "trailing pipe error"

out=$(run "| echo a"$'\n'"exit")
has "$out" "syntax error near unexpected token \`\\|'" "leading pipe error"

# 5) 内建命令：cd/jobs；只显示 BG/ST；错误目录
section "Builtins: cd, jobs"
out=$(run "cd /"$'\n'"pwd"$'\n'"exit")
eq "$out" "/" "cd / ; pwd"

out=$(run "cd ~"$'\n'"pwd"$'\n'"exit")
has "$out" "^/" "cd ~ ; pwd emits absolute path"

out=$(run "cd /no/such/dir"$'\n'"exit")
has "$out" "^cd: No such file or directory$" "cd prints error"

# 6) 后台作业 / jobs 输出格式 / 不阻塞 shell
section "Background jobs"
out=$( "$SHELL_BIN" -p <<'EOF3'
sleep 2 &
echo AFTER_BG
jobs
exit
EOF3
)
has "$out" "^AFTER_BG$" "BG job does not block"
has "$out" "^[0-9]+: sleep 2 &?$" "jobs lists BG job with jid: cmdline"

# 7) bg/fg（新会话起 JID=1；fg 等待）
section "bg/fg basic"
out=$( "$SHELL_BIN" -p <<'EOF4'
sleep 1 &
jobs
fg %1
echo FG_DONE
exit
EOF4
)
has "$out" "^FG_DONE$" "fg %1 waited for job to finish"

# 8) bg/fg 错误分支（无效 jid / pid）
section "bg/fg errors"
out=$(run "bg %9999"$'\n'"exit")
has "$out" "^%9999: No such job$" "bg unknown %jid"

out=$(run "fg 424242"$'\n'"exit")
has "$out" "^\(424242\): No such process$" "fg unknown pid"

# 9) 空行/空白/exit
section "Empty lines / exit"
out=$( "$SHELL_BIN" -p <<'EOF5'
    
     
exit
EOF5
)
eq "$out" "" "blank lines do nothing"
ok "exit exits cleanly"

echo
echo "========== SUMMARY =========="
echo "PASS: $pass"
echo "FAIL: $fail"
((fail==0)) && { echo "🎉 All auto tests passed"; exit 0; } || { echo "⚠️ Some tests failed"; exit 1; }
