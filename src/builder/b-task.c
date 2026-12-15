/*
 * sai-builder task acquisition
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 *  MA  02110-1301  USA
 */

#include <libwebsockets.h>
#include <sys/stat.h>
#include <assert.h>
#include <fcntl.h>
#include <errno.h>
#include <stdlib.h> /* realpath() on posix */

#include "sai-git-hash.h"
#include "b-private.h"

const char *git_helper_sh =
	"#!/usr/bin/env bash\n"
	"export PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/sbin:/usr/sbin\n"
	"# a credential prompt on the pty would sit silently until the build timeout\n"
	"export GIT_TERMINAL_PROMPT=0\n"
	"echo \"git_helper_sh: starting\"\n"
	"\n"
	"# The mirror is shared by every task on the builder, and many of them may be\n"
	"# starting at once.  Only the holder of $LOCK changes it, so a damaged mirror is\n"
	"# repaired by one task while the rest wait for it.  The lock is a symlink naming\n"
	"# the holder's pid, so a holder that was killed can be detected and its lock\n"
	"# broken, instead of wedging every later task on the builder.\n"
	"\n"
	"mirror_has_ref() {\n"
	"    git -C \"$1\" cat-file -e \"refs/heads/ref-$HASH\" 2>/dev/null\n"
	"}\n"
	"\n"
	"mirror_fetch() {\n"
	"    local r\n"
	"\n"
	"    echo \"git_helper_sh: fetching $REF from $REMOTE_URL into $1\"\n"
	"    diag_start\n"
	"    SECONDS=0\n"
	/*
	 * The auto gc a fetch may need runs detached by default, on after the
	 * fetch returned: here that would outlive the step, in its cgroup, and
	 * be killed with it, so the mirror would never get its gc.  It runs
	 * inside the step instead, and the step waits for it.
	 */
	"    git -c gc.autoDetach=false -C \"$1\" fetch -q \"$REMOTE_URL\" \"+$REF:refs/heads/ref-$HASH\"\n"
	"    r=$?\n"
	"    diag_stop $r\n"
	"    if [ $r -eq 0 ]; then\n"
	"        echo \"git_helper_sh: fetched in ${SECONDS}s\"\n"
	"    else\n"
	"        echo \"git_helper_sh: fetch failed (exit $r) after ${SECONDS}s\"\n"
	"    fi\n"
	"\n"
	"    return $r\n"
	"}\n"
	"\n"
	"# DIAGNOSTIC: a fetch on some builders stalls for ~124s and is then reset.\n"
	"# Each fetch into the mirror is traced: git's http headers and negotiation,\n"
	"# the TCP connection's state every second, its packet headers if tcpdump\n"
	"# can run here, and the kernel's TCP counters.  A fetch that worked only\n"
	"# says how long it took and how much it negotiated; one that failed dumps\n"
	"# the lot, then diag_experiments repeats it with one thing changed at a\n"
	"# time, each cut short after 20s of stall, so the log says what avoids it.\n"
	"\n"
	"DIAG=\n"
	"DIAG_TCPDUMP=\n"
	"DIAG_SS=\n"
	"\n"
	"# run a command that wants CAP_NET_RAW / CAP_NET_ADMIN, as root if we can be\n"
	"diag_priv() {\n"
	"    if [ \"$(id -u)\" = 0 ]; then\n"
	"        \"$@\"\n"
	"    elif command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then\n"
	"        sudo -n \"$@\"\n"
	"    else\n"
	"        \"$@\"\n"
	"    fi\n"
	"}\n"
	"\n"
	"diag_addrs() {\n"
	"    local host=${REMOTE_URL#*://}\n"
	"\n"
	"    host=${host%%/*}\n"
	"    host=${host##*@}\n"
	"    host=${host%%:*}\n"
	"    DIAG_ADDRS=$(getent ahosts \"$host\" 2>/dev/null | awk '{print $1}' | sort -u)\n"
	"    DIAG_PCAPF=\n"
	"    DIAG_SSF=\n"
	"    for a in $DIAG_ADDRS; do\n"
	"        DIAG_PCAPF=\"${DIAG_PCAPF:+$DIAG_PCAPF or }host $a\"\n"
	"        case \"$a\" in\n"
	"        *:*) DIAG_SSF=\"${DIAG_SSF:+$DIAG_SSF or }dst [$a]\" ;;\n"
	"        *)   DIAG_SSF=\"${DIAG_SSF:+$DIAG_SSF or }dst $a\" ;;\n"
	"        esac\n"
	"    done\n"
	"}\n"
	"\n"
	"diag_start() {\n"
	"    local i z=\n"
	"\n"
	"    DIAG=$(mktemp -d \"$HOME/git-mirror/diag.XXXXXX\") || { DIAG=; return; }\n"
	"    diag_addrs\n"
	"    DIAG_NSTAT0=$(nstat -az 2>/dev/null)\n"
	"    if [ -n \"$DIAG_PCAPF\" ] && command -v tcpdump >/dev/null 2>&1; then\n"
	"        # a root tcpdump drops to its own user, which can't write in $DIAG\n"
	"        if [ \"$(id -u)\" = 0 ] || sudo -n true 2>/dev/null; then\n"
	"            z=\"-Z $(id -un)\"\n"
	"        fi\n"
	"        diag_priv tcpdump -i any -nn -s 128 -U $z -w \"$DIAG/pcap\" \\\n"
	"                  \"tcp and ($DIAG_PCAPF)\" >\"$DIAG/tcpdump.err\" 2>&1 &\n"
	"        DIAG_TCPDUMP=$!\n"
	"        for i in $(seq 25); do\n"
	"            grep -q listening \"$DIAG/tcpdump.err\" 2>/dev/null && break\n"
	"            kill -0 $DIAG_TCPDUMP 2>/dev/null || break\n"
	"            sleep 0.2\n"
	"        done\n"
	"    fi\n"
	"    if [ -n \"$DIAG_SSF\" ] && command -v ss >/dev/null 2>&1; then\n"
	"        # the sleep is a child of the loop: killing the loop alone would\n"
	"        # leave it running on, in the step's cgroup, for up to a second\n"
	"        ( trap 'kill $s 2>/dev/null; exit' TERM\n"
	"          while :; do\n"
	"            echo \"--- $(date +%T.%N | cut -c1-12)\"\n"
	"            ss -tino \"( $DIAG_SSF )\" | sed 1d\n"
	"            sleep 1 & s=$!\n"
	"            wait $s\n"
	"          done ) >\"$DIAG/ss\" 2>&1 &\n"
	"        DIAG_SS=$!\n"
	"    fi\n"
	"    export GIT_TRACE_CURL=\"$DIAG/curl\" GIT_TRACE_CURL_NO_DATA=1 GIT_TRACE_PACKET=\"$DIAG/pkt\"\n"
	"}\n"
	"\n"
	"diag_reap() {\n"
	"    [ -n \"$1\" ] || return 0\n"
	"    diag_priv kill \"$1\" 2>/dev/null\n"
	"    wait \"$1\" 2>/dev/null\n"
	"}\n"
	"\n"
	"diag_stop() {\n"
	"    unset GIT_TRACE_CURL GIT_TRACE_CURL_NO_DATA GIT_TRACE_PACKET\n"
	"    diag_reap \"$DIAG_TCPDUMP\"\n"
	"    diag_reap \"$DIAG_SS\"\n"
	"    DIAG_TCPDUMP=\n"
	"    DIAG_SS=\n"
	"    [ -n \"$DIAG\" ] || return 0\n"
	"    echo \"git_helper_sh: diag: $(cat \"$DIAG/pkt\" 2>/dev/null | grep -c 'pack> want ') wants, $(cat \"$DIAG/pkt\" 2>/dev/null | grep -c 'pack> have ') haves, $(cat \"$DIAG/curl\" 2>/dev/null | grep -c '=> Send header: [A-Z]* /') http requests\"\n"
	"    [ \"$1\" -eq 0 ] || diag_report\n"
	"    rm -rf \"$DIAG\"\n"
	"    DIAG=\n"
	"}\n"
	"\n"
	"diag_dev() {\n"
	"    local a\n"
	"\n"
	"    for a in $DIAG_ADDRS; do\n"
	"        ip route get \"$a\" 2>/dev/null | sed -n 's/.* dev \\([^ ]*\\).*/\\1/p' | head -1\n"
	"        return\n"
	"    done\n"
	"}\n"
	"\n"
	"diag_report() {\n"
	"    local dev k n\n"
	"\n"
	"    echo \"git_helper_sh: diag: ===== failed fetch =====\"\n"
	"    echo \"  now $(date -u +%FT%T.%NZ), up $(cut -d' ' -f1 /proc/uptime 2>/dev/null)s, uid $(id -u), kernel $(uname -r)\"\n"
	"    echo \"  $(git --version), $(curl -V 2>/dev/null | head -1)\"\n"
	"    echo \"  remote resolves to: $(echo $DIAG_ADDRS)\"\n"
	"    echo \"  mirror has $(git -C \"$MIRROR_PATH\" for-each-ref refs/ | wc -l) refs, newest commit $(git -C \"$MIRROR_PATH\" for-each-ref --sort=-committerdate --count=1 --format='%(committerdate:iso8601)' refs/)\"\n"
	"    git -C \"$MIRROR_PATH\" config --show-origin --get-regexp '^(http|protocol|fetch|pack|core)\\.' 2>/dev/null | sed 's/^/  config: /'\n"
	"    for k in net.ipv4.tcp_ecn net.ipv4.tcp_mtu_probing net.ipv4.tcp_timestamps \\\n"
	"             net.ipv4.tcp_sack net.ipv4.tcp_window_scaling net.ipv4.tcp_rmem \\\n"
	"             net.ipv4.tcp_congestion_control net.core.default_qdisc; do\n"
	"        echo \"  $k = $(sysctl -n $k 2>/dev/null)\"\n"
	"    done\n"
	"    dev=$(diag_dev)\n"
	"    for k in $DIAG_ADDRS; do\n"
	"        echo \"  route: $(ip route get \"$k\" 2>&1 | head -1)\"\n"
	"    done\n"
	"    if [ -n \"$dev\" ]; then\n"
	"        ip -s link show dev \"$dev\" 2>&1 | sed 's/^/  /'\n"
	"        command -v ethtool >/dev/null 2>&1 && \\\n"
	"            ethtool -k \"$dev\" 2>&1 | grep -E 'offload|segmentation|checksumming' | grep -v fixed | sed 's/^/  /'\n"
	"    fi\n"
	"\n"
	"    echo \"git_helper_sh: diag: --- git's http, headers only\"\n"
	"    n=$(wc -l <\"$DIAG/curl\" 2>/dev/null)\n"
	"    # less the TLS handshake detail and the server's security headers\n"
	"    grep -v -E 'TLSv1|CAfile|CApath|Certificate level|subject|issuer|start date|expire date|\\.netrc|Recv header, |Send header, |Recv header: (strict-transport|referrer|x-|permissions|content-security|expires|pragma|cache-control|alt-svc)' \\\n"
	"        \"$DIAG/curl\" 2>/dev/null >\"$DIAG/curl.f\"\n"
	"    n=$(wc -l <\"$DIAG/curl.f\")\n"
	"    head -n 300 \"$DIAG/curl.f\"\n"
	"    [ \"${n:-0}\" -le 300 ] || echo \"  ... $((n - 300)) more lines\"\n"
	"    echo \"git_helper_sh: diag: --- end of git's negotiation\"\n"
	"    tail -n 30 \"$DIAG/pkt\" 2>/dev/null\n"
	"\n"
	"    echo \"git_helper_sh: diag: --- TCP counters that moved\"\n"
	"    { echo \"$DIAG_NSTAT0\" | sed 's/^/0 /'; nstat -az 2>/dev/null | sed 's/^/1 /'; } | \\\n"
	"        awk '$1 == 0 { a[$2] = $3; next }\n"
	"             $3 != a[$2] && $2 ~ /Abort|Drop|Retrans|Lost|Timeout|Zero|Reset|Rst|Prune|Collapse|OFO|Err|Fail|PMTU|Frag|Probe|Recovery|DSACK/ {\n"
	"                 printf \"  %s +%d\\n\", $2, $3 - a[$2] }'\n"
	"\n"
	"    echo \"git_helper_sh: diag: --- connection state each second, first and last\"\n"
	"    if [ -s \"$DIAG/ss\" ]; then\n"
	"        n=$(wc -l <\"$DIAG/ss\")\n"
	"        head -n 24 \"$DIAG/ss\"\n"
	"        if [ \"$n\" -gt 84 ]; then\n"
	"            echo \"  ... $((n - 84)) lines\"\n"
	"            tail -n 60 \"$DIAG/ss\"\n"
	"        else\n"
	"            tail -n +25 \"$DIAG/ss\"\n"
	"        fi\n"
	"    else\n"
	"        echo \"  (no ss samples)\"\n"
	"    fi\n"
	"\n"
	"    echo \"git_helper_sh: diag: --- packets\"\n"
	"    if [ -s \"$DIAG/pcap\" ]; then\n"
	"        tcpdump -r \"$DIAG/pcap\" -nn -ttttt 2>/dev/null >\"$DIAG/pkts\"\n"
	"        n=$(wc -l <\"$DIAG/pkts\")\n"
	"        echo \"  $n packets; SYN, FIN, RST and zero windows:\"\n"
	"        grep -E 'Flags \\[[^]]*[SFR]|win 0,' \"$DIAG/pkts\" | head -n 60\n"
	"        echo \"  the last 60, timed from the first:\"\n"
	"        tail -n 60 \"$DIAG/pkts\"\n"
	"    else\n"
	"        echo \"  (no capture: $(head -c 300 \"$DIAG/tcpdump.err\" 2>/dev/null || echo no tcpdump here))\"\n"
	"    fi\n"
	"    echo \"git_helper_sh: diag: ===== end =====\"\n"
	"}\n"
	"\n"
	"# One fetch with one thing changed, into a scratch repo so the mirror is not\n"
	"# changed and no try is helped by an earlier one.  \"mirror\" borrows the\n"
	"# mirror's objects and so negotiates with its refs as haves, like the real\n"
	"# fetch; \"empty\" has nothing, like a fresh clone.\n"
	"\n"
	"diag_try() {\n"
	"    local label=$1 base=$2 copts=$3 fopts=$4 d r out haves\n"
	"\n"
	"    d=$(mktemp -d \"$HOME/git-mirror/diagtry.XXXXXX\") || return\n"
	"    git init -q --bare \"$d/r\" || { rm -rf \"$d\"; return; }\n"
	"    [ \"$base\" = mirror ] && echo \"$MIRROR_PATH/objects\" >\"$d/r/objects/info/alternates\"\n"
	"    SECONDS=0\n"
	"    out=$(GIT_TRACE_PACKET=\"$d/pkt\" git -C \"$d/r\" -c http.lowSpeedLimit=1000 \\\n"
	"          -c http.lowSpeedTime=20 $copts fetch -q $fopts \"$REMOTE_URL\" \\\n"
	"          \"+$REF:refs/heads/diag\" 2>&1)\n"
	"    r=$?\n"
	"    haves=$(cat \"$d/pkt\" 2>/dev/null | grep -c 'pack> have ')\n"
	"    if [ $r -eq 0 ]; then\n"
	"        printf '  %-10s ok      %3ss  %s haves\\n' \"$label\" \"$SECONDS\" \"$haves\"\n"
	"    else\n"
	"        printf '  %-10s FAILED  %3ss  %s haves: %s\\n' \"$label\" \"$SECONDS\" \"$haves\" \\\n"
	"               \"$(echo \"$out\" | grep -v '^$' | head -1)\"\n"
	"    fi\n"
	"    rm -rf \"$d\"\n"
	"}\n"
	"\n"
	"diag_experiments() {\n"
	"    local dev feats f\n"
	"\n"
	"    echo \"git_helper_sh: diag: ===== trying the fetch again, one change each =====\"\n"
	"    diag_try same      mirror \"\"                                       \"\"\n"
	"    # without -q the server is asked for progress, which keeps a quiet response moving\n"
	"    diag_try progress  mirror \"\"                                       \"--progress\"\n"
	"    diag_try empty     empty  \"\"                                       \"\"\n"
	"    diag_try http1.1   mirror \"-c http.version=HTTP/1.1\"               \"\"\n"
	"    diag_try http2     mirror \"-c http.version=HTTP/2\"                 \"\"\n"
	"    diag_try proto-v0  mirror \"-c protocol.version=0\"                  \"\"\n"
	"    diag_try postbuf   mirror \"-c http.postBuffer=104857600\"           \"\"\n"
	"    diag_try skipping  mirror \"-c fetch.negotiationAlgorithm=skipping\" \"\"\n"
	"    diag_try ipv4      mirror \"\"                                       \"-4\"\n"
	"    diag_try ipv6      mirror \"\"                                       \"-6\"\n"
	"    diag_try same      mirror \"\"                                       \"\"\n"
	"\n"
	"    dev=$(diag_dev)\n"
	"    if [ -n \"$dev\" ] && command -v ethtool >/dev/null 2>&1; then\n"
	"        feats=$(ethtool -k \"$dev\" 2>/dev/null | awk -F': ' '\n"
	"            /^(tcp-segmentation-offload|generic-segmentation-offload|generic-receive-offload|large-receive-offload): on$/ { print $1 }')\n"
	"        if [ -n \"$feats\" ]; then\n"
	"            f=$(echo \"$feats\" | sed 's/tcp-segmentation-offload/tso/;s/generic-segmentation-offload/gso/;s/generic-receive-offload/gro/;s/large-receive-offload/lro/' | sed 's/$/ off/' | tr '\\n' ' ')\n"
	"            if diag_priv ethtool -K \"$dev\" $f 2>/dev/null; then\n"
	"                diag_try \"no-offload\" mirror \"\" \"\"\n"
	"                diag_priv ethtool -K \"$dev\" ${f// off/ on} 2>/dev/null\n"
	"            else\n"
	"                echo \"  no-offload not tried: can't change $dev's offloads as uid $(id -u)\"\n"
	"            fi\n"
	"        fi\n"
	"    fi\n"
	"    echo \"git_helper_sh: diag: ===== end =====\"\n"
	"}\n"
	"\n"
	"# After a fetch has failed, say what the remote's host resolves to from this\n"
	"# builder and whether it answers over each address family, so the log explains\n"
	"# the failure itself.  Costs nothing on the success path, and each probe is\n"
	"# bounded to a few seconds.\n"
	"\n"
	"remote_diagnose() {\n"
	"    local url=$1 scheme host probe f out\n"
	"\n"
	"    case \"$url\" in\n"
	"    *://*)\n"
	"        scheme=${url%%://*}\n"
	"        host=${url#*://}\n"
	"        host=${host%%/*}\n"
	"        host=${host##*@}\n"
	"        host=${host%%:*}\n"
	"        ;;\n"
	"    *@*:*)\n"
	"        scheme=ssh\n"
	"        host=${url%%:*}\n"
	"        host=${host##*@}\n"
	"        ;;\n"
	"    *)\n"
	"        echo \"git_helper_sh: $url is a local path, nothing to probe\"\n"
	"        return 0\n"
	"        ;;\n"
	"    esac\n"
	"\n"
	"    if command -v dig >/dev/null 2>&1; then\n"
	"        out=$(dig +short \"$host\" A \"$host\" AAAA 2>&1)\n"
	"    elif command -v getent >/dev/null 2>&1; then\n"
	"        out=$(getent ahosts \"$host\" 2>&1 | awk '{print $1}' | sort -u)\n"
	"    elif command -v host >/dev/null 2>&1; then\n"
	"        out=$(host \"$host\" 2>&1)\n"
	"    elif command -v nslookup >/dev/null 2>&1; then\n"
	"        out=$(nslookup \"$host\" 2>&1 | grep -i '^address' | sed 1d)\n"
	"    else\n"
	"        out=\"(no dig, getent, host or nslookup on this builder)\"\n"
	"    fi\n"
	"    echo \"git_helper_sh: $host resolves here to:\"\n"
	"    echo \"${out:-(nothing)}\" | sed 's/^/    /'\n"
	"\n"
	"    case \"$scheme\" in\n"
	"    http|https) ;;\n"
	"    *)\n"
	"        echo \"git_helper_sh: not probing a $scheme remote\"\n"
	"        return 0\n"
	"        ;;\n"
	"    esac\n"
	"    if ! command -v curl >/dev/null 2>&1; then\n"
	"        echo \"git_helper_sh: no curl on this builder to probe with\"\n"
	"        return 0\n"
	"    fi\n"
	"    probe=\"${url%/}/info/refs?service=git-upload-pack\"\n"
	"    for f in 4 6; do\n"
	"        echo \"git_helper_sh: probing $host over IPv$f:\"\n"
	"        curl \"-$f\" -sS -o /dev/null --connect-timeout 5 -m 10 \\\n"
	"             -w '    http %{http_code} from [%{remote_ip}] in %{time_total}s\\n' \\\n"
	"             \"$probe\" 2>&1 | sed 's/^curl: /    curl: /'\n"
	"    done\n"
	"\n"
	"    return 0\n"
	"}\n"
	"\n"
	"# Taking the lock and breaking a stale one both happen inside $GATE, so a\n"
	"# breaker can't remove a lock a new holder took after it looked at the old one\n"
	"\n"
	"gate_take() {\n"
	"    mkdir \"$GATE\" 2>/dev/null && return 0\n"
	"    # a task killed inside the gate must not wedge us\n"
	"    if [ -n \"$(find \"$GATE\" -maxdepth 0 -mmin +1 2>/dev/null)\" ]; then\n"
	"        rmdir \"$GATE\" 2>/dev/null\n"
	"    fi\n"
	"\n"
	"    return 1\n"
	"}\n"
	"\n"
	"lock_take() {\n"
	"    local r=1\n"
	"\n"
	"    gate_take || return 1\n"
	"    ln -s \"$$\" \"$LOCK\" 2>/dev/null && r=0\n"
	"    rmdir \"$GATE\"\n"
	"\n"
	"    return $r\n"
	"}\n"
	"\n"
	"lock_release() {\n"
	"    if [ \"$(readlink \"$LOCK\" 2>/dev/null)\" = \"$$\" ]; then\n"
	"        rm -f \"$LOCK\"\n"
	"    fi\n"
	"}\n"
	"\n"
	"# True if $LOCK names a holder that is no longer running.  Outside $GATE this\n"
	"# is only a hint, since the holder may release it and exit while we look.\n"
	"\n"
	"lock_stale() {\n"
	"    STALE_PID=$(readlink \"$LOCK\" 2>/dev/null) || return 1\n"
	"    case \"$STALE_PID\" in\n"
	"    ''|*[!0-9]*) return 0 ;;\n"
	"    esac\n"
	"    kill -0 \"$STALE_PID\" 2>/dev/null || return 0\n"
	"    # the pid may have been reused since the holder died, or be its zombie\n"
	"    command -v ps >/dev/null 2>&1 || return 1\n"
	"    ps -o args= -p \"$STALE_PID\" 2>/dev/null | grep -q git_helper && return 1\n"
	"\n"
	"    return 0\n"
	"}\n"
	"\n"
	"lock_break() {\n"
	"    gate_take || return 0\n"
	"    # inside the gate the lock can be released, but not retaken\n"
	"    if lock_stale && [ \"$(readlink \"$LOCK\" 2>/dev/null)\" = \"$STALE_PID\" ]; then\n"
	"        echo \"git_helper_sh: breaking stale mirror lock of pid $STALE_PID\"\n"
	"        rm -f \"$LOCK\"\n"
	"    fi\n"
	"    rmdir \"$GATE\"\n"
	"\n"
	"    return 0\n"
	"}\n"
	"\n"
	"# Refs whose object is missing make every later fetch into the mirror fail.\n"
	"# True if any were dropped.\n"
	"\n"
	"drop_broken_refs() {\n"
	"    local oid ref dropped=1\n"
	"\n"
	"    while read -r oid ref; do\n"
	"        if ! git -C \"$MIRROR_PATH\" cat-file -e \"$oid\" 2>/dev/null; then\n"
	"            echo \"git_helper_sh: dropping $ref, its object is missing\"\n"
	"            git -C \"$MIRROR_PATH\" update-ref -d \"$ref\" && dropped=0\n"
	"        fi\n"
	"    done < <(git -C \"$MIRROR_PATH\" for-each-ref --format='%(objectname) %(refname)' refs/heads/)\n"
	"\n"
	"    return $dropped\n"
	"}\n"
	"\n"
	"# Fetch into a fresh mirror and swap it in.  Tasks already past this step may\n"
	"# still be checking out from the old one, so it is moved aside and only removed\n"
	"# once it is an hour old, and the refs it can still serve are carried over.\n"
	"\n"
	"mirror_rebuild() {\n"
	"    echo \"git_helper_sh: mirror is damaged, rebuilding it\"\n"
	"    git init -q --bare \"$NEW\" || return 1\n"
	"    if ! mirror_fetch \"$NEW\"; then\n"
	"        rm -rf \"$NEW\"\n"
	"        remote_diagnose \"$REMOTE_URL\"\n"
	"        return 1\n"
	"    fi\n"
	"    if ! git -C \"$NEW\" fetch -q \"$MIRROR_PATH\" \"refs/heads/*:refs/heads/*\" >/dev/null 2>&1; then\n"
	"        echo \"git_helper_sh: not every old mirror ref could be carried over\"\n"
	"    fi\n"
	"    rm -rf \"$OLD\"\n"
	"    mv \"$MIRROR_PATH\" \"$OLD\" || return 1\n"
	"    touch \"$OLD\"\n"
	"    mv \"$NEW\" \"$MIRROR_PATH\"\n"
	"}\n"
	"\n"
	"OPERATION=$1\n"
	"shift\n"
	"if [ \"$OPERATION\" == \"mirror\" ]; then\n"
	"    REMOTE_URL=$1\n"
	"    REF=$2\n"
	"    HASH=$3\n"
	"    MIRROR_PATH=\"$HOME/git-mirror/$4\"\n"
	"    LOCK=\"$MIRROR_PATH.lck\"\n"
	"    GATE=\"$MIRROR_PATH.gate\"\n"
	"    NEW=\"$MIRROR_PATH.new\"\n"
	"    OLD=\"$MIRROR_PATH.old\"\n"
	"    mkdir -p \"$HOME/git-mirror\" || exit 1\n"
	"    if mirror_has_ref \"$MIRROR_PATH\"; then\n"
	"        exit 0\n"
	"    fi\n"
	"    WAITED=0\n"
	"    while ! lock_take; do\n"
	"        if lock_stale; then\n"
	"            lock_break\n"
	"        else\n"
	"            if [ $((WAITED % 60)) -eq 0 ]; then\n"
	"                echo \"git mirror locked by pid $(readlink \"$LOCK\" 2>/dev/null), waiting...\"\n"
	"            fi\n"
	"            WAITED=$((WAITED + 1))\n"
	"        fi\n"
	"        sleep 1\n"
	"    done\n"
	"    trap lock_release EXIT\n"
	"    trap 'exit 1' HUP INT TERM\n"
	"    # another task may have fetched it while we waited\n"
	"    if mirror_has_ref \"$MIRROR_PATH\"; then\n"
	"        exit 0\n"
	"    fi\n"
	"    if [ -n \"$(find \"$OLD\" -maxdepth 0 -mmin +60 2>/dev/null)\" ]; then\n"
	"        rm -rf \"$OLD\"\n"
	"    fi\n"
	"    rm -rf \"$NEW\"\n"
	"    if [ ! -f \"$MIRROR_PATH/HEAD\" ]; then\n"
	"        rm -rf \"$MIRROR_PATH\"\n"
	"        git init -q --bare \"$MIRROR_PATH\" || exit 1\n"
	"    fi\n"
	"    if mirror_fetch \"$MIRROR_PATH\"; then\n"
	"        exit 0\n"
	"    fi\n"
	"    echo \"git_helper_sh: checking whether the mirror is to blame\"\n"
	"    if drop_broken_refs && mirror_fetch \"$MIRROR_PATH\"; then\n"
	"        exit 0\n"
	"    fi\n"
	"    if git -C \"$MIRROR_PATH\" fsck --connectivity-only --no-dangling >/dev/null 2>&1; then\n"
	"        echo \"git_helper_sh: the mirror is fine, the problem is reaching $REMOTE_URL from this builder\"\n"
	"        diag_experiments\n"
	"        remote_diagnose \"$REMOTE_URL\"\n"
	"        exit 1\n"
	"    fi\n"
	"    mirror_rebuild || exit 1\n"
	"elif [ \"$OPERATION\" == \"checkout\" ]; then\n"
	"    MIRROR_PATH=\"$HOME/git-mirror/$1\"\n"
	"    BUILD_DIR=$2\n"
	"    HASH=$3\n"
	"    echo \"git_helper_sh: checking out $HASH from $MIRROR_PATH into $BUILD_DIR\"\n"
	"    if [ ! -d \"$BUILD_DIR/.git\" ]; then\n"
	"        rm -rf \"$BUILD_DIR\"\n"
	"        mkdir -p \"$BUILD_DIR\" || exit 1\n"
	"        git -C \"$BUILD_DIR\" init || exit 1\n"
	"    fi\n"
	"    # the mirror may be mid-swap after a rebuild\n"
	"    TRIES=0\n"
	"    while ! git -C \"$BUILD_DIR\" fetch \"$MIRROR_PATH\" \"ref-$HASH\"; do\n"
	"        TRIES=$((TRIES + 1))\n"
	"        if [ $TRIES -ge 5 ]; then\n"
	"            exit 2\n"
	"        fi\n"
	"        sleep 2\n"
	"    done\n"
	"    git -C \"$BUILD_DIR\" checkout -f \"$HASH\" || exit 1\n"
	"    git -C \"$BUILD_DIR\" clean -fdx || exit 1\n"
	"else\n"
	"    exit 1\n"
	"fi\n"
	"echo \">>> Git helper script finished.\"\n"
	"exit 0\n"
;

const char *git_helper_bat =
	"@echo off\n"
	"setlocal EnableDelayedExpansion\n"
	"set \"PATH=%PATH%;C:\\Program Files\\Git\\cmd;C:\\Windows\\System32;C:\\Windows\"\n"
	"echo \"git_helper_bat: starting\"\n"
	"set \"OPERATION=%~1\"\n"
	"echo \"OPERATION: !OPERATION!\"\n"
	"if /i \"!OPERATION!\"==\"mirror\" goto :mirror\n"
	"if /i \"!OPERATION!\"==\"checkout\" goto :checkout\n"
	"exit /b 1\n"
	"\n"
	"rem The mirror is shared by every task on the builder, and many of them may be\n"
	"rem starting at once.  Only the holder of the lock dir changes it, so a damaged\n"
	"rem mirror is repaired by one task while the rest wait for it.  A holder that\n"
	"rem was killed can't remove its lock, so a lock older than an hour is broken.\n"
	"\n"
	":mirror\n"
	"set \"REMOTE_URL=%~2\"\n"
	"set \"REF=%~3\"\n"
	"set \"HASH=%~4\"\n"
	"set \"MIRROR_PATH=%HOME%\\git-mirror\\%~5\"\n"
	"set \"LOCK=!MIRROR_PATH!.lock\"\n"
	"set \"GATE=!MIRROR_PATH!.gate\"\n"
	"set \"NEW=!MIRROR_PATH!.new\"\n"
	"set \"OLD=!MIRROR_PATH!.old\"\n"
	"echo \"REMOTE_URL: !REMOTE_URL!\"\n"
	"echo \"REF: !REF!\"\n"
	"echo \"HASH: !HASH!\"\n"
	"echo \"MIRROR_PATH: !MIRROR_PATH!\"\n"
	"if not exist \"%HOME%\\git-mirror\\\" mkdir \"%HOME%\\git-mirror\"\n"
	"call :mirror_has_ref \"!MIRROR_PATH!\"\n"
	"if not errorlevel 1 exit /b 0\n"
	"set \"WAITED=0\"\n"
	":lock_wait\n"
	"call :lock_take\n"
	"if not errorlevel 1 goto :locked\n"
	"set /a \"SAID=WAITED %% 60\"\n"
	"if !SAID! equ 0 (\n"
	"    echo \"git mirror locked, waiting...\"\n"
	"    call :lock_break\n"
	")\n"
	"set /a \"WAITED+=1\"\n"
	"ping -n 2 127.0.0.1 >nul\n"
	"goto :lock_wait\n"
	"\n"
	":locked\n"
	"rem another task may have fetched it while we waited\n"
	"call :mirror_has_ref \"!MIRROR_PATH!\"\n"
	"if not errorlevel 1 goto :unlock_ok\n"
	"if exist \"!OLD!\\\" (\n"
	"    call :older_than \"!OLD!\" 60\n"
	"    if not errorlevel 1 call :rmtree \"!OLD!\"\n"
	")\n"
	"call :rmtree \"!NEW!\"\n"
	"if not exist \"!MIRROR_PATH!\\HEAD\" (\n"
	"    call :rmtree \"!MIRROR_PATH!\"\n"
	"    git init -q --bare \"!MIRROR_PATH!\"\n"
	"    if errorlevel 1 goto :unlock_fail\n"
	")\n"
	"call :mirror_fetch \"!MIRROR_PATH!\"\n"
	"if not errorlevel 1 goto :unlock_ok\n"
	"echo \"git_helper_bat: fetch failed, checking the mirror\"\n"
	"call :drop_broken_refs\n"
	"if not errorlevel 1 (\n"
	"    call :mirror_fetch \"!MIRROR_PATH!\"\n"
	"    if not errorlevel 1 goto :unlock_ok\n"
	")\n"
	"git -C \"!MIRROR_PATH!\" fsck --connectivity-only --no-dangling >nul 2>&1\n"
	"if not errorlevel 1 (\n"
	"    echo \"git_helper_bat: mirror is intact, the fetch from !REMOTE_URL! is what fails\"\n"
	"    goto :unlock_fail\n"
	")\n"
	"call :mirror_rebuild\n"
	"if errorlevel 1 goto :unlock_fail\n"
	":unlock_ok\n"
	"rmdir \"!LOCK!\" 2>nul\n"
	"exit /b 0\n"
	":unlock_fail\n"
	"rmdir \"!LOCK!\" 2>nul\n"
	"exit /b 1\n"
	"\n"
	":mirror_has_ref\n"
	"git -C \"%~1\" cat-file -e \"refs/heads/ref-!HASH!\" >nul 2>&1\n"
	"exit /b\n"
	"\n"
	":mirror_fetch\n"
	"git -C \"%~1\" fetch -q \"!REMOTE_URL!\" \"+!REF!:refs/heads/ref-!HASH!\" 2>&1\n"
	"exit /b\n"
	"\n"
	"rem Taking the lock and breaking a stale one both happen inside the gate dir,\n"
	"rem so a breaker can't remove a lock a new holder took after it looked\n"
	"\n"
	":lock_take\n"
	"mkdir \"!GATE!\" 2>nul || goto :lock_take_busy\n"
	"set \"TOOK=1\"\n"
	"mkdir \"!LOCK!\" 2>nul && set \"TOOK=0\"\n"
	"rmdir \"!GATE!\"\n"
	"exit /b !TOOK!\n"
	":lock_take_busy\n"
	"rem a task killed inside the gate must not wedge us\n"
	"call :older_than \"!GATE!\" 1\n"
	"if not errorlevel 1 rmdir \"!GATE!\" 2>nul\n"
	"exit /b 1\n"
	"\n"
	":lock_break\n"
	"if not exist \"!LOCK!\\\" exit /b 0\n"
	"call :older_than \"!LOCK!\" 60\n"
	"if errorlevel 1 exit /b 0\n"
	"mkdir \"!GATE!\" 2>nul || exit /b 0\n"
	"call :older_than \"!LOCK!\" 60\n"
	"if not errorlevel 1 (\n"
	"    echo \"git_helper_bat: breaking stale mirror lock\"\n"
	"    rmdir \"!LOCK!\" 2>nul\n"
	")\n"
	"rmdir \"!GATE!\"\n"
	"exit /b 0\n"
	"\n"
	"rem Refs whose object is missing make every later fetch into the mirror fail.\n"
	"rem Succeeds if any were dropped.\n"
	"\n"
	":drop_broken_refs\n"
	"set \"DROPPED=1\"\n"
	"for /f \"tokens=1,2\" %%a in ('git -C \"%MIRROR_PATH%\" for-each-ref \"--format=%%(objectname) %%(refname)\" refs/heads/') do (\n"
	"    git -C \"!MIRROR_PATH!\" cat-file -e %%a >nul 2>&1\n"
	"    if errorlevel 1 (\n"
	"        echo \"git_helper_bat: dropping %%b, its object is missing\"\n"
	"        git -C \"!MIRROR_PATH!\" update-ref -d %%b && set \"DROPPED=0\"\n"
	"    )\n"
	")\n"
	"exit /b !DROPPED!\n"
	"\n"
	"rem Fetch into a fresh mirror and swap it in.  Tasks already past this step may\n"
	"rem still be checking out from the old one, so it is moved aside and only\n"
	"rem removed once it is an hour old, and the refs it can still serve are carried\n"
	"rem over.  Windows refuses to move a dir something has open, so we may have to\n"
	"rem wait for those checkouts.\n"
	"\n"
	":mirror_rebuild\n"
	"echo \"git_helper_bat: mirror is damaged, rebuilding it\"\n"
	"git init -q --bare \"!NEW!\"\n"
	"if errorlevel 1 exit /b 1\n"
	"call :mirror_fetch \"!NEW!\"\n"
	"if errorlevel 1 (\n"
	"    call :rmtree \"!NEW!\"\n"
	"    exit /b 1\n"
	")\n"
	"git -C \"!NEW!\" fetch -q \"!MIRROR_PATH!\" \"refs/heads/*:refs/heads/*\" >nul 2>&1\n"
	"if errorlevel 1 echo \"git_helper_bat: not every old mirror ref could be carried over\"\n"
	"call :rmtree \"!OLD!\"\n"
	"if exist \"!OLD!\\\" (\n"
	"    echo \"git_helper_bat: the previous old mirror is still in use\"\n"
	"    call :rmtree \"!NEW!\"\n"
	"    exit /b 1\n"
	")\n"
	"set \"TRIES=0\"\n"
	":rebuild_retire\n"
	"move \"!MIRROR_PATH!\" \"!OLD!\" >nul 2>&1 && goto :rebuild_swap\n"
	"set /a \"TRIES+=1\"\n"
	"if !TRIES! geq 10 (\n"
	"    echo \"git_helper_bat: the old mirror is busy, leaving it in place\"\n"
	"    call :rmtree \"!NEW!\"\n"
	"    exit /b 1\n"
	")\n"
	"ping -n 3 127.0.0.1 >nul\n"
	"goto :rebuild_retire\n"
	":rebuild_swap\n"
	"rem its age now counts from being retired\n"
	"type nul > \"!OLD!\\sai-retired\"\n"
	"move \"!NEW!\" \"!MIRROR_PATH!\" >nul\n"
	"exit /b\n"
	"\n"
	":older_than\n"
	"set \"SAI_AGE_PATH=%~1\"\n"
	"set \"SAI_AGE_MINS=%~2\"\n"
	"powershell -NoProfile -NonInteractive -Command \"$ErrorActionPreference = 'Stop'; if (((Get-Date) - (Get-Item -LiteralPath $env:SAI_AGE_PATH).LastWriteTime).TotalMinutes -gt $env:SAI_AGE_MINS) { exit 0 }; exit 1\" >nul 2>&1\n"
	"exit /b\n"
	"\n"
	":rmtree\n"
	"if not exist \"%~1\\\" exit /b 0\n"
	"del /f /s /q \"%~1\" >nul 2>&1\n"
	"rmdir /s /q \"%~1\" 2>nul\n"
	"exit /b 0\n"
	"\n"
	":checkout\n"
	"set \"MIRROR_PATH=%HOME%\\git-mirror\\%~2\"\n"
	"set \"BUILD_DIR=%~3\"\n"
	"set \"HASH=%~4\"\n"
	"echo \"MIRROR_PATH: !MIRROR_PATH!\"\n"
	"echo \"BUILD_DIR: !BUILD_DIR!\"\n"
	"echo \"HASH: !HASH!\"\n"
	"if not exist \"!BUILD_DIR!\\.git\" (\n"
	"    call :rmtree \"!BUILD_DIR!\"\n"
	"    mkdir \"!BUILD_DIR!\"\n"
	"    git -C \"!BUILD_DIR!\" init\n"
	"    if errorlevel 1 exit /b 1\n"
	")\n"
	"rem the mirror may be mid-swap after a rebuild\n"
	"set \"TRIES=0\"\n"
	":checkout_fetch\n"
	"git -C \"!BUILD_DIR!\" fetch \"!MIRROR_PATH!\" \"ref-!HASH!\"\n"
	"if not errorlevel 1 goto :checkout_fetched\n"
	"set /a \"TRIES+=1\"\n"
	"if !TRIES! geq 5 exit /b 2\n"
	"ping -n 3 127.0.0.1 >nul\n"
	"goto :checkout_fetch\n"
	":checkout_fetched\n"
	"git -C \"!BUILD_DIR!\" checkout -f \"!HASH!\"\n"
	"if errorlevel 1 exit /b 1\n"
	"git -C \"!BUILD_DIR!\" clean -fdx\n"
	"echo \">>> Git helper script finished.\"\n"
	"exit /b 0\n"
;



/*
 * The job dir for a task is named from the last 8 chars of its uuid.  Both the
 * acceptance path (which has to protect the dir before any nspawn exists) and
 * the nspawn setup need it.
 *
 * Not from its first ones: they are the event's uuid, which all of its tasks
 * share.  When they were half the name, two tasks of an event on one builder
 * could get the same job dir, and the first to finish deleted it under the
 * other.
 */

void
saib_task_jobdir_vn(char *dest, size_t dest_len, const char *task_uuid)
{
	size_t l = strlen(task_uuid);

	if (dest_len <= SAI_BUILD_HASH_LEN || l < SAI_BUILD_HASH_LEN)
		lws_strncpy(dest, task_uuid, dest_len);
	else
		lws_strncpy(dest, task_uuid + l - SAI_BUILD_HASH_LEN,
			    SAI_BUILD_HASH_LEN + 1);

	/* the uuid came from the server, and this is a path component */
	lws_filename_purify_inplace(dest);
}

/*
 * The server keeps re-offering a task we refused, so an explanation of the
 * refusal has to be rate-limited or it becomes the task's log.  One line per
 * task per minute is enough to see why a task sat around.
 */

static int
saib_refusal_loggable(const char *task_uuid)
{
	static char last_uuid[65];
	static lws_usec_t last_us;
	lws_usec_t now = lws_now_usecs();

	if (!strcmp(last_uuid, task_uuid) &&
	    now - last_us < 60 * LWS_US_PER_SEC)
		return 0;

	lws_strncpy(last_uuid, task_uuid, sizeof(last_uuid));
	last_us = now;

	return 1;
}

/*
 * What the idle slices we are stopping still have reserved: it's as good as
 * free for the real work that we are stopping them for
 */

static void
saib_idletask_yielding_res(uint64_t *ram_kib, uint64_t *disk_kib)
{
	*ram_kib = *disk_kib = 0;

	lws_start_foreach_dll(struct lws_dll2 *, mp, builder.sai_plat_owner.head) {
		struct sai_plat *xsp = lws_container_of(mp, struct sai_plat,
							sai_plat_list);

		lws_start_foreach_dll(struct lws_dll2 *, p, xsp->nspawn_owner.head) {
			struct sai_nspawn *xns = lws_container_of(p,
						struct sai_nspawn, list);

			if (xns->idle_yield) {
				*ram_kib += xns->res_ram_kib;
				*disk_kib += xns->res_disk_kib;
			}

		} lws_end_foreach_dll(p);

	} lws_end_foreach_dll(mp);
}

/*
 * Refusing an offer makes the server mark us busy, and it only offers us work
 * again when we reintroduce ourselves, which we do when one of our tasks ends;
 * if it was a new task we refused, it still offers the next steps of the tasks
 * we started meanwhile, since we refused it to keep their slots for them.
 * When we refuse for lack of resources, nothing we are running may be about
 * to end, eg, we're running nothing and waiting for old job dirs to be
 * deleted: so then reintroduce ourselves after a while anyway, to be offered
 * the work again and see if it fits by then.
 */

#define SAIB_REINTRODUCE_US (15 * LWS_US_PER_SEC)

static void
saib_reintroduce_cb(lws_sorted_usec_list_t *sul)
{
	lws_start_foreach_dll(struct lws_dll2 *, d,
			      builder.sai_plat_server_owner.head) {
		struct sai_plat_server *spm = lws_container_of(d,
					struct sai_plat_server, list);

		if (spm->ss &&
		    saib_srv_queue_json_fragments_helper(spm->ss,
					lsm_schema_map_plat,
					LWS_ARRAY_SIZE(lsm_schema_map_plat),
					&builder.sai_plat_owner))
			lwsl_warn("%s: unable to queue plats for %s\n",
				  __func__, spm->name ? spm->name : "?");
	} lws_end_foreach_dll(d);
}

static void
saib_reintroduce_later(void)
{
	lws_sul_schedule(builder.context, 0, &builder.sul_reintroduce,
			 saib_reintroduce_cb, SAIB_REINTRODUCE_US);
}

/*
 * The OOM killer took part of a step.  The reservations we admitted on
 * added up to more than the machine could really hold: they're estimates,
 * and the OS, the page cache and whatever else is on the machine aren't in
 * them.  What they added up to when it struck is a demonstrated limit, so
 * from now on they may add up to nine tenths of that at most, until we're
 * restarted.  Each time it strikes the limit can only come down.
 */

void
saib_ram_oom_noted(void)
{
	uint64_t reserved = builder.ram_reserved_kib;
	lws_usec_t now = lws_now_usecs();

	if (!reserved)
		return;

	/*
	 * One incident, one lesson: its victims reap one by one as their
	 * artifacts upload, each seeing fewer reservations still held than
	 * the one before, and the last would set the budget to a fraction of
	 * what the machine demonstrably carried.  The first to report says
	 * what was on the machine when it struck.
	 */
	if (builder.ram_oom_at && now - builder.ram_oom_at < 60 * LWS_US_PER_SEC)
		return;
	builder.ram_oom_at = now;

	if (!builder.ram_oom_kib || reserved < builder.ram_oom_kib)
		builder.ram_oom_kib = reserved;

	lwsl_warn("%s: the OOM killer struck with %lluMiB reserved by our "
		  "steps: admitting up to %lluMiB from now, not %lluMiB\n",
		  __func__, (unsigned long long)(reserved / 1024),
		  (unsigned long long)((builder.ram_oom_kib * 9) / 10 / 1024),
		  (unsigned long long)(builder.ram_limit_kib / 1024));
}

static int
saib_can_accept_task(struct sai_plat_server *spm, sai_task_t *task,
		     sai_plat_t *sp)
{
	uint64_t yield_ram_kib, yield_disk_kib, ram_reserved_kib,
		 disk_reserved_kib;
	unsigned int tc = sp->job_limit ? sp->job_limit :
					  SAIB_DEF_JOB_LIMIT;
#if 0
	unsigned int free_ram = saib_get_free_ram_kib();
	unsigned int total_ram = saib_get_total_ram_kib();
	unsigned int free_disk = saib_get_free_disk_kib(builder.home);
	unsigned int total_disk = saib_get_total_disk_kib(builder.home);
//	int cpu_load = saib_get_system_cpu(&builder);
#endif

	uint64_t whole = builder.ram_limit_kib, est_mem_guess = 0,
		 est_mem_short = 0;
	unsigned int executing = 0, est_mem_was = 0;

	/* what proved too much, if the OOM killer has struck since we started */
	if (builder.ram_oom_kib && (builder.ram_oom_kib * 9) / 10 < whole)
		whole = (builder.ram_oom_kib * 9) / 10;

	/*
	 * An ephemeral builder exists for one task, or one event: the one it
	 * took, so the affinity is locked when a task is accepted, below.
	 * Here we only hold it to what it already took.
	 */

	if (builder.one_shot_active && builder.one_shot_task_uuid[0] &&
	    strcmp(builder.one_shot_task_uuid, task->uuid)) {
		lwsl_notice("%s: reject task %s: one-shot affinity locked to %s\n",
			    __func__, task->uuid, builder.one_shot_task_uuid);
		return 1;
	}

	if (sp->powering_down) {
		lwsl_notice("%s: reject task %s: powering down\n", __func__,
			    task->uuid);
		return 1;
	}

	if (builder.event_affinity_active && builder.event_affinity[0] &&
	    strcmp(builder.event_affinity, task->event_uuid)) {
		lwsl_notice("%s: reject task %s: affinity locked to %s\n",
			    __func__, task->uuid, builder.event_affinity);
		return 1;
	}

	saib_idletask_yielding_res(&yield_ram_kib, &yield_disk_kib);
	ram_reserved_kib = builder.ram_reserved_kib > yield_ram_kib ?
				builder.ram_reserved_kib - yield_ram_kib : 0;
	disk_reserved_kib = builder.disk_reserved_kib > yield_disk_kib ?
				builder.disk_reserved_kib - yield_disk_kib : 0;

	/*
	 * Count what's running first: it's cheap, and refusing for it later
	 * would waste the deletions the disk check below may start, and could
	 * say in the task log that we are running it after all, when we aren't
	 */

	lws_start_foreach_dll(struct lws_dll2 *, p, sp->nspawn_owner.head) {
		struct sai_nspawn *xns = lws_container_of(p, struct sai_nspawn, list);
		if (!xns->idle_yield && /* going away to make room */
		    (xns->state == NSSTATE_INIT ||
		     xns->state == NSSTATE_MOUNTING ||
		     xns->state == NSSTATE_EXECUTING_STEPS))
			executing++;
	} lws_end_foreach_dll(p);

	if (executing >= tc) {
		lwsl_notice("%s: reject task %s: already running %u tasks\n",
			    __func__, task->uuid, tc);
		return 1; /* nope */
	}

	/*
	 * Taking a task's first step commits us to all of its steps, but a
	 * task between two of them has no nspawn, so it isn't counted above.
	 * If we start new tasks in those gaps, we have more started than we
	 * can run, and each step that finishes frees a slot that whichever
	 * offer comes first takes: often not the next step of the task that
	 * just gave it up, which is refused BUSY and waits for another, while
	 * its job dir sits on our disk.  So a new task waits until the ones we
	 * started fit in our slots with it.
	 */

	if (!task->build_step) {
		unsigned int between;
		char vn[16];

		saib_task_jobdir_vn(vn, sizeof(vn), task->uuid);
		between = saib_jobdir_holds_between_steps(sp, vn);

		if (executing + between >= tc) {
			lwsl_notice("%s: reject task %s: %u running and %u "
				    "between steps, of %u\n", __func__,
				    task->uuid, executing, between, tc);
			return 1;
		}
	}

	/*
	 * The estimates are what this task or step took the last times it ran
	 * on this builder.  They are only a guess, and must not be able to
	 * keep it from running forever: what we hold back for our other work
	 * comes back when it finishes, so it's worth waiting for, but if the
	 * estimate is more than we can have even with nothing else going on,
	 * no amount of waiting will get it.
	 *
	 * The budget is what was free when we started, not more: the steps'
	 * peaks are counted as if they all come at once, because when a push
	 * starts a dozen tasks together, they do.  Overcommitting it by a
	 * third let 12 steps on to a 4GB machine and the OOM killer took 10.
	 */

	{
		uint64_t budget, avail;

		/*
		 * A step we know nothing about would reserve nothing, so any
		 * number of them could start at once: count it as an eighth
		 * of the machine until it has run here
		 */
		if (!task->est_peak_mem_kib) {
			est_mem_guess = whole / 8;
			task->est_peak_mem_kib = (unsigned int)est_mem_guess;
		}

		/*
		 * Bigger than our whole budget: it wants all of it, then, and
		 * runs as soon as nothing else holds any
		 */
		if (task->est_peak_mem_kib > whole) {
			est_mem_was = task->est_peak_mem_kib;
			task->est_peak_mem_kib = (unsigned int)whole;
		}

		budget = ram_reserved_kib > whole ? 0 : whole - ram_reserved_kib;

		if (budget < task->est_peak_mem_kib) {
			if (saib_refusal_loggable(task->uuid))
				saib_task_logf(spm, NULL, task->uuid,
					"Builder %s can't take this step yet: "
					"needs %uMiB RAM, %lluMiB of its "
					"%lluMiB budget left", sp->name,
					(unsigned int)(task->est_peak_mem_kib / 1024),
					(unsigned long long)(budget / 1024),
					(unsigned long long)(whole / 1024));
			saib_reintroduce_later();
			return 2; /* nope, not as big as that */
		}

		/*
		 * The reservations are estimates, and what else is on the
		 * machine isn't in them at all.  Whatever they add up to, a
		 * step can't start on a machine that doesn't have what it
		 * needs free right now, with an eighth to spare: when the
		 * steps already running are eating more than they were
		 * estimated at, each new one would be admitted and die on
		 * arrival, as fast as the deaths freed the slots.
		 */

		avail = saib_get_free_ram_kib();
		if (avail && avail < task->est_peak_mem_kib + whole / 8) {
			/*
			 * That's worth waiting for while something of ours is
			 * running, to end and give its memory back.  With
			 * nothing of ours on the machine, this is what there
			 * is, and a step counted as the most any step took
			 * here, on a machine with less than that and the
			 * eighth free when idle, was refused every 15s for
			 * the two hours it had the job dir and then failed
			 * for not finishing.  It runs on what there is, and
			 * the log says so when that's less than it's counted
			 * as.
			 */
			if (builder.ram_reserved_kib) {
				if (saib_refusal_loggable(task->uuid))
					saib_task_logf(spm, NULL, task->uuid,
						"Builder %s can't take this step yet: "
						"needs %uMiB RAM and only %lluMiB is "
						"free right now", sp->name,
						(unsigned int)(task->est_peak_mem_kib / 1024),
						(unsigned long long)(avail / 1024));
				saib_reintroduce_later();
				return 2;
			}

			if (avail < task->est_peak_mem_kib)
				est_mem_short = avail;
		}
	}

	{
		uint64_t free_disk = saib_get_free_disk_kib(builder.home);
		uint64_t needed_disk = (uint64_t)task->est_disk_kib +
						disk_reserved_kib;
		char vn[16];

		/* leave 12.5% of free space as a safety margin */
		if (free_disk < needed_disk + (free_disk / 8)) {
			uint64_t want = needed_disk + (free_disk / 8);
			int clearing;

			/*
			 * Try to make room, but never at the cost of the job
			 * dir of the very task we are being offered: its
			 * earlier steps' output is in there
			 */

			saib_task_jobdir_vn(vn, sizeof(vn), task->uuid);

			if (want > 0xffffffffull)
				want = 0xffffffffull;

			clearing = saib_deletion_free_kib((unsigned int)want, vn);

			/*
			 * Wait while we are clearing space, or for our other
			 * steps to finish and give theirs back.  But with
			 * neither, waiting won't find it any more space.
			 */

			if (clearing || disk_reserved_kib) {
				if (saib_refusal_loggable(task->uuid))
					saib_task_logf(spm, NULL, task->uuid,
						"Builder %s can't take this step yet: "
						"needs %lluMiB (step %uMiB + %lluMiB "
						"reserved by other steps), only %lluMiB "
						"free on %s", sp->name,
						(unsigned long long)(needed_disk / 1024),
						(unsigned int)(task->est_disk_kib / 1024),
						(unsigned long long)(disk_reserved_kib / 1024),
						(unsigned long long)(free_disk / 1024),
						builder.home);

				saib_reintroduce_later();
				return 1;
			}

			saib_task_logf(spm, NULL, task->uuid,
				"Builder %s is taking this step although it "
				"used %uMiB of disk before and there's only "
				"%lluMiB free on %s, with nothing more to clear "
				"and no other steps' reservations to wait for: "
				"it may run out of space", sp->name,
				(unsigned int)(task->est_disk_kib / 1024),
				(unsigned long long)(free_disk / 1024),
				builder.home);
		}
	}

	if (est_mem_was)
		saib_task_logf(spm, NULL, task->uuid,
			"Builder %s is taking this step although it peaked at "
			"%uMiB RAM before, more than its whole %lluMiB budget: "
			"it may run short", sp->name, est_mem_was / 1024,
			(unsigned long long)(whole / 1024));

	if (est_mem_short)
		saib_task_logf(spm, NULL, task->uuid,
			"Builder %s is taking this step although it is counted "
			"as %uMiB RAM and only %lluMiB is free, with nothing "
			"else of its own running to wait for: it may run short",
			sp->name, (unsigned int)(task->est_peak_mem_kib / 1024),
			(unsigned long long)(est_mem_short / 1024));

	if (est_mem_guess)
		saib_task_logf(spm, NULL, task->uuid,
			"Builder %s has no memory history for this step, "
			"counting it as %lluMiB, an eighth of its %lluMiB "
			"budget", sp->name,
			(unsigned long long)(est_mem_guess / 1024),
			(unsigned long long)(whole / 1024));

	return 0; /* acceptable */
}

/*
 * Idle tasks
 *
 * The server only offers us idle tasks for a platform when it has nothing real
 * for that platform, and when the platform's conf share of idle time allows.
 * But "idle" is about this whole builder: we don't take idle work while any of
 * our platforms has real work, or had it within the settle time, and when real
 * work is offered to any of them, we stop all our idle slices to make way.
 */

static int
saib_idletask_should_decline(sai_plat_t *sp)
{
	lws_usec_t now = lws_now_usecs();
	unsigned int ours = 0;

	if (!sp->idle_share) {
		lwsl_notice("%s: %s: no idle share\n", __func__, sp->name);
		return 1;
	}

	/* these modes are for a builder that exists for one real thing */
	if (builder.one_shot_active || builder.event_affinity_active)
		return 1;

	if (builder.last_real_us &&
	    now - builder.last_real_us <
			(lws_usec_t)sp->idle_settle_secs * LWS_US_PER_SEC) {
		lwsl_notice("%s: %s: real work too recently\n", __func__,
			    sp->name);
		return 1;
	}

	lws_start_foreach_dll(struct lws_dll2 *, mp, builder.sai_plat_owner.head) {
		struct sai_plat *xsp = lws_container_of(mp, struct sai_plat,
							sai_plat_list);

		lws_start_foreach_dll(struct lws_dll2 *, p, xsp->nspawn_owner.head) {
			struct sai_nspawn *xns = lws_container_of(p,
						struct sai_nspawn, list);

			if (!xns->task)
				continue;

			if (!xns->task->idle) {
				lwsl_notice("%s: %s: has real work\n",
					    __func__, sp->name);
				return 1;
			}

			if (xsp == sp && !xns->idle_yield)
				ours++;

		} lws_end_foreach_dll(p);

	} lws_end_foreach_dll(mp);

	if (ours >= sp->idle_instances) {
		lwsl_notice("%s: %s: already running %u idle tasks\n",
			    __func__, sp->name, ours);
		return 1;
	}

	return 0;
}

/* real work is coming... stop every idle slice we have to make way for it */

static void
saib_idletask_yield_all(void)
{
	lws_start_foreach_dll(struct lws_dll2 *, mp, builder.sai_plat_owner.head) {
		struct sai_plat *xsp = lws_container_of(mp, struct sai_plat,
							sai_plat_list);

		lws_start_foreach_dll(struct lws_dll2 *, p, xsp->nspawn_owner.head) {
			struct sai_nspawn *xns = lws_container_of(p,
						struct sai_nspawn, list);

			if (!xns->task || !xns->task->idle || xns->idle_yield)
				continue;

			lwsl_notice("%s: yielding idle task %s\n", __func__,
				    xns->task->uuid);

			xns->idle_yield = 1;

			if (saib_pool_waiter_abort(xns) ||
			    saib_inputs_abort(xns))
				/* it hadn't started, waiting for its pool */
				continue;

			if (!xns->op || !xns->op->lsp)
				/*
				 * Nothing running to stop, eg, between
				 * spawning and uploading; it reports as
				 * yielded when it's destroyed
				 */
				continue;

			xns->user_cancel = 1;
			xns->term_budget = 5;
			lws_sul_schedule(builder.context, 0,
					 &xns->sul_task_cancel,
					 saib_sul_task_cancel, 1);

		} lws_end_foreach_dll(p);

	} lws_end_foreach_dll(mp);
}

#if !defined(WIN32)
static char csep = '/';
#else
static char csep = '\\';
#endif

static void saib_start_artifact_upload(struct sai_nspawn *ns);


int
saib_set_ns_state(struct sai_nspawn *ns, int state)
{
	struct sai_plat_server *spm;

	if (!ns)
		return -1;

	spm = ns->spm;

	lwsl_notice("%s: ns=%p (%s) changing state from %d to %d\n", __func__, 
		(void*)ns, ns->task ? ns->task->uuid : "null", ns->state, state);

	ns->state		= (uint8_t)state;
	ns->state_changed	= 1;

	switch (state) {
	case NSSTATE_EXECUTING_STEPS:
	    if (ns->spm && !ns->spm->sul_load_report.list.owner)
		lws_sul_schedule(ns->builder->context, 0,
				 &ns->spm->sul_load_report,
				 saib_sul_load_report_cb, 1);
	    break;

	case NSSTATE_UPLOADING_ARTIFACTS:
		saib_start_artifact_upload(ns);
		break;

	case NSSTATE_FAILED:
		/*
		 * Only when nothing said how it ended: the server tells a
		 * timeout, a signal or a stop apart by what's in here
		 */
		if (!ns->retcode)
			ns->retcode = SAISPRF_EXIT | 254;
		saib_task_grace(ns);
		break;
	default:
		break;
	}

	if (!spm || !spm->ss)
		return 0;

	int ret = lws_ss_request_tx(spm->ss) ? -1 : 0;
	if (ret)
		lwsl_notice("TRAP: saib_set_ns_state lws_ss_request_tx failed\n");
	return ret;
}

/*
 * update all servers we're connected to about builder status / optional reject
 */

int
saib_queue_task_status_update(sai_plat_t *sp, struct sai_plat_server *spm,
			      const sai_task_t *task, unsigned int ecode,
			      unsigned int reason)
{
	struct sai_rejection rej;

	if (!spm)
		return -1;

	if (!spm->ss)
		return 0;

	memset(&rej, 0, sizeof(rej));

	/*
	 * Queue a builder task status update
	 */

	lws_strncpy(rej.task_uuid, task->uuid, sizeof(rej.task_uuid));

	lws_snprintf(rej.host_platform, sizeof(rej.host_platform), "%s", sp->name);

	rej.ecode		= ecode;
	rej.reason		= (uint8_t)reason;
	/*
	 * Say which step we mean, so the server can tell a report about the
	 * step the task is at from one about a step it has moved past
	 */
	rej.step		= (unsigned int)task->build_step + 1;

	if (saib_srv_queue_json_fragments_helper(spm->ss, lsm_schema_json_task_rej,
				LWS_ARRAY_SIZE(lsm_schema_json_task_rej), &rej)) {
		lwsl_notice("TRAP: saib_queue_task_status_update saib_srv_queue_json_fragments_helper failed\n");
		return -1;
	}

	return 0;
}

void
saib_task_destroy(struct sai_nspawn *ns)
{
	int n;

	/*
	 * The last in-flight artifact upload calls this from its own
	 * DESTROYING; if we got here first via the cleaner or cancel paths, the
	 * outstanding artifact destroys below would otherwise call us back
	 * reentrantly.
	 */

	if (ns->destroying)
		return;
	ns->destroying = 1;

	lwsl_notice("====== saib_task_destroy START (ns=%p, uuid=%s, spm=%p) ======\n",
		(void*)ns, ns->task ? ns->task->uuid : "null", (void*)ns->spm);

	lwsl_notice("%s: destroying task %s\n", __func__,
		    ns->task ? ns->task->uuid : "null");

	lws_sul_cancel(&ns->sul_cleaner);
	lws_sul_cancel(&ns->sul_task_cancel);

	/* sync what the task left in its pool, if it has one */
	saib_pool_detach(ns);
	/* stop fetching its inputs, if it still was */
	saib_inputs_detach(ns);

	/*
	 * Any artifact uploads still referencing us must go first... their
	 * DESTROYING unlinks their temp file and accounts against
	 * ns->count_artifacts, but skips the recursive destroy since we are
	 * already destroying.
	 */

	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1,
				   ns->artifact_owner.head) {
		sai_artifact_t *ap = lws_container_of(d, sai_artifact_t, list);
		struct lws_ss_handle *h = ap->ss;

		lwsl_notice("%s: destroying in-flight artifact %s\n", __func__,
			    ap->path);

		lws_ss_destroy(&h);
	} lws_end_foreach_dll_safe(d, d1);

	if (ns->list.owner && ns->list.owner->count == 1) {
		int m = 0;

		/*
		 * Is it the case that none of the platforms have
		 * any ongoing jobs then?  We don't any more.
		 *
		 * If nobody does, start the grace time for suspend.
		 */

		lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1,
			   builder.sai_plat_owner.head) {
			struct sai_plat *sp = lws_container_of(d,
				  struct sai_plat, sai_plat_list);
			if (sp->nspawn_owner.count)
				m++;
		} lws_end_foreach_dll_safe(d, d1);

		/*
		 * Schedule informing all the servers we're connected to
		 */

		if (!m && !builder.shell_owner.head) {
#if defined(__APPLE__)
			if (!saib_need_wakelock()) {
				lwsl_notice("%s: last task finished, scheduling wakelock release\n", __func__);
				lws_sul_schedule(builder.context, 0,
					 &builder.sul_release_wakelock,
					 sul_release_wakelock_cb,
					 30 * LWS_US_PER_SEC);
			}
#endif
			/*
			 * the reassess at the end of the destroy starts the
			 * idle grace time
			 */
		}
	}

	if (ns->task) {
		unsigned int ecode = (unsigned int)ns->retcode;

		if (ns->idle_yield)
			/*
			 * We stopped this idle slice, it's not a failure
			 * whatever the process had to say about it
			 */
			ecode = SAISPRF_TERMINATED | SAISPRF_YIELDED |
				(ns->idle_overran ? SAISPRF_OVERRAN : 0);

		if (!ns->task->idle)
			/* real work idles us only after the settle time */
			builder.last_real_us = lws_now_usecs();

		saib_queue_task_status_update(ns->sp, ns->spm, ns->task,
					      ecode, SAI_TASK_REASON_DESTROYED);

		/*
		 * Only ever give back what this ns took.  Giving back the
		 * task's estimate for an ns that never reserved anything (it
		 * failed during setup) underflowed these, after which every
		 * offered task looked disk-starved and the deletion path
		 * purged job dirs to try to make room that was never missing.
		 */

		builder.ram_reserved_kib  -= builder.ram_reserved_kib < ns->res_ram_kib ?
					builder.ram_reserved_kib : ns->res_ram_kib;
		builder.disk_reserved_kib -= builder.disk_reserved_kib < ns->res_disk_kib ?
					builder.disk_reserved_kib : ns->res_disk_kib;
		ns->res_ram_kib = 0;
		ns->res_disk_kib = 0;
		if (ns->spm)
			lws_sul_schedule(builder.context, 0,
					 &ns->spm->sul_load_report,
					 saib_sul_load_report_cb, 1);
	}

	/*
	 * If able, builder should reintroduce himself to get another task.
	 *
	 * Only after saying the step ended: the server takes our
	 * reintroduction as room for more, and until it hears the step
	 * ended, the task still looks to it like it's running, not waiting
	 * for its next step.  So it offered a new task into the gap, counted
	 * it as load when it planned the next step a moment later, and
	 * held that step back for it, only for us to refuse the new task to
	 * keep that step's slot.
	 */

	if (ns->spm) {

		saib_srv_queue_json_fragments_helper(ns->spm->ss,
				lsm_schema_map_plat,
				LWS_ARRAY_SIZE(lsm_schema_map_plat),
				&builder.sai_plat_owner);

               /*
                * If spm is holding on to us as the last reference point,
                * we can't be used any more since we are goneski
                */
               if (ns->spm->last_logging_nspawn == &ns->list)
                       ns->spm->last_logging_nspawn = NULL;
	}

	if (ns->script_path[0])
		unlink(ns->script_path);

	for (n = 0; n < (int)LWS_ARRAY_SIZE(ns->vhosts); n++)
		if (ns->vhosts[n]) {
			lws_vhost_destroy(ns->vhosts[n]);
			ns->vhosts[n] = NULL;
		}

	if (ns->slp_control.sockpath[0])
		unlink(ns->slp_control.sockpath);
	for (n = 0; n < (int)LWS_ARRAY_SIZE(ns->slp); n++)
		if (ns->slp[n].sockpath[0])
			unlink(ns->slp[n].sockpath);

	/*
	 * If stdwsi are lurking around, we can't destroy the ns,
	 * since they will touch it during their close handling.
	 */

	if (ns->task && ns->inp_vn[0]) {
		int step_ok = (ns->retcode & SAISPRF_EXIT) &&
			      !(ns->retcode & 0xff);
		int last_step = ns->task->build_step ==
					ns->task->build_step_count - 1;

		if ((step_ok && !last_step) || ns->cancel_resumes) {
			/*
			 * More steps of this task are coming, but each step is
			 * its own nspawn: from here until the next step is
			 * offered there is no live nspawn pointing at the job
			 * dir, and the deletion paths only spare dirs that
			 * have one.  Hold it over the gap, or the next step
			 * finds its src/ tree gone.  That includes a step we
			 * stopped because the task was paused, or rewound to
			 * run a step again: it goes on from there later.
			 */
			saib_jobdir_hold(ns->inp_vn, ns->sp);
		} else {
			/*
			 * Either we're done or we failed.  Failed job dirs are
			 * deliberately left for inspection, so just drop the
			 * hold and let the normal age / disk pressure rules
			 * decide when they go.
			 */
			saib_jobdir_release(ns->inp_vn);

			if (ns->erase_on_destroy) {
				/*
				 * sai-server asked for the job dir to go, and
				 * the step that was in it has stopped now
				 */
				lwsl_notice("%s: task %s stopped, requesting "
					    "deletion of job dir %s\n", __func__,
					    ns->task->uuid, ns->inp);
#if defined(LWS_WITH_STUB)
				if (builder.mgr_deletion &&
				    saib_deletion_request(ns->inp_vn) < 0)
					lwsl_err("%s: failed to queue deletion\n",
						 __func__);
#endif
			} else
			if (step_ok) {
				/* Task succeeded completely, clean up the dir */

				lwsl_notice("%s: task %s succeeded (all %d steps), requesting deletion of job dir %s\n",
					    __func__, ns->task->uuid,
					    ns->task->build_step_count, ns->inp);
#if defined(LWS_WITH_STUB)
				if (builder.mgr_deletion &&
				    saib_deletion_request(ns->inp_vn) < 0)
					lwsl_err("%s: failed to queue deletion\n",
						 __func__);
#endif
			}
		}
	}

	if (ns->task && ns->task->ac_task_container) {
		struct lwsac *ac = ns->task->ac_task_container;
		 /* contains the task object */
		lwsac_free(&ac);
		ns->task = NULL;
	}

	lws_dll2_remove(&ns->list);
	lwsl_user("%s: free(ns) %p\n", __func__, (void *)ns);
	free(ns);

	saib_reassess_idle_situation();
	lwsl_notice("====== saib_task_destroy completely finished ======\n");
}

static void
saib_sub_cleaner_cb(lws_sorted_usec_list_t *sul)
{
	struct sai_nspawn *ns = lws_container_of(sul, struct sai_nspawn,
						 sul_cleaner);
	lwsl_warn("%s: +++++ Task completion grace period ended with ns alive\n", __func__);

	if (ns->op && ns->op->lsp) {
		if (!ns->term_budget)
			saib_task_logf(ns->spm, ns, NULL,
				       "Step %d completed but its process is "
				       "still alive after the grace period, "
				       "terminating it",
				       ns->task ? ns->task->build_step + 1 : 0);

		lwsl_notice("%s: +++++++++++ killing child process (budget %d)\n", __func__, ns->term_budget);
		lws_spawn_piped_kill_child_process(ns->op->lsp);

		if (!ns->term_budget)
			ns->term_budget = 10;

		/* give it a few goes to react to the signal */
		if (--ns->term_budget) {
			lws_sul_schedule(builder.context, 0, &ns->sul_cleaner,
					 saib_sub_cleaner_cb, 250 * LWS_US_PER_MS);
			return;
		}

		saib_task_logf(ns->spm, ns, NULL,
			       "Unable to terminate the step process, "
			       "abandoning it: the builder may have a stray "
			       "process left behind");

		lwsl_err("%s: ============= unable to kill child process -> destroying ns forcibly\n", __func__);
		/*
		 * It refused to die after a few seconds... we are giving up on it.
		 * Break the link between the op and the ns, so if the op and its
		 * process ever do die, the reap callback will see ns is NULL and
		 * just free the op.
		 */
		ns->op->ns = NULL;
		/*
		 * And lose our link to the op, so saib_task_destroy() doesn't
		 * try to kill it again.  Because op->ns is NULL, we are leaving
		 * responsibility for freeing op to the eventual reap action.
		 */
		ns->op = NULL;
	}

	saib_task_destroy(ns);
}

void
saib_task_grace(struct sai_nspawn *ns)
{
	lwsl_err("%s: +++++ starting task %s grace wait\n", __func__, ns->task ? ns->task->uuid : "null");
	lws_sul_schedule(builder.context, 0, &ns->sul_cleaner,
			 saib_sub_cleaner_cb, 20 * LWS_USEC_PER_SEC);
}


static int
artifact_glob_cb(void *data, const char *path)
{
	struct sai_nspawn *ns = (struct sai_nspawn *)data;
	const char *p, *ph = NULL;
	struct lws_ss_handle *h;
	char upp[256], s[384];
	sai_artifact_t *ap = NULL;
	int n;

	/*
	 * "path" passed the filter...
	 *
	 * In order that we can maximize usage of the CI builder, first mv
	 * the artifact from path to ns->inp + "uploads/"
	 * + filename part
	 */

#if !defined(WIN32)
	{
		char rp[384], rip[384];
		size_t rl;

		/*
		 * The glob came from repo-controlled .sai.json, so before we
		 * rename the match away, make sure the resolved path really
		 * sits under the instance dir: a symlink planted in the build
		 * dir points the scan at host files outside it even when the
		 * pattern itself looked clean.
		 */

		if (!realpath(path, rp) || !realpath(ns->inp, rip))
			return 1;

		rl = strlen(rip);
		if (strncmp(rp, rip, rl) || (rp[rl] && rp[rl] != '/')) {
			lwsl_err("%s: artifact '%s' resolves outside the "
				 "instance dir, skipping\n", __func__, path);
			return 1;
		}
	}
#endif

	p = path;
	while (*p) {
		if (*p == '/' || *p == '\\')
			ph = p + 1;
		p++;
	}

	if (!ph)
		return 1;

	/*
	 * This builder might complete another task that happens to create the
	 * same- named artifact before we finish uploading this one, trashing
	 * the temp copy on disk.  So we add the timestamp in the temp upload
	 * copy filename that this can't happen.
	 */

	lws_snprintf(upp, sizeof(upp), "%s../.sai-uploads/%llu-%s", ns->inp,
		     (unsigned long long)lws_now_usecs(), ph);

	n = lws_snprintf(s, sizeof(s), ">saib> Artifact: %s\n", upp);
	saib_log_chunk_create(ns, s, (size_t)n, 3);

	lwsl_notice("%s: moving %s -> %s\n", __func__, path, upp);
	if (rename(path, upp)) {
		lwsl_err("%s: mv artifact %s %s failed\n", __func__, path, upp);
		saib_task_logf(ns->spm, ns, NULL, "Artifact %s: unable to move "
			       "it aside to upload it (errno %d)", ph, errno);
		return 1;
	}

	/* pass upp in as the opaque data... we use it during CREATING */

	if (lws_ss_create(builder.context, 0, &ssi_sai_artifact, upp, &h,
			  NULL, NULL)) {
		lwsl_err("%s: failed to create secure stream\n",
			 __func__);
		saib_task_logf(ns->spm, ns, NULL, "Artifact %s: unable to "
			       "start its upload", ph);
		unlink(upp);
		return -1;
	}

	ap = lws_ss_to_user_object(h);
	/* take a copy so we can unlink the path later */
	lws_strncpy(ap->path, upp, sizeof(ap->path));

	/*
	 * The upload outlives the task's own steps and must know its ns, so
	 * DESTROYING can account for it and destroy the ns when the last one
	 * finishes; and saib_task_destroy() can find and kill in-flight uploads
	 * if it goes first.  The SS user object is zalloc'd, so without this
	 * ap->ns is NULL.
	 */

	ap->ns = ns;
	lws_dll2_add_tail(&ap->list, &ns->artifact_owner);

	lwsl_notice("%s: artifact ss created '%s'\n", __func__, ap->path);
	ns->count_artifacts++;

	lws_strncpy(ap->task_uuid, ns->task->uuid, sizeof(ap->task_uuid));
	lws_strncpy(ap->artifact_up_nonce, ns->task->art_up_nonce,
		    sizeof(ap->artifact_up_nonce));
	lws_strncpy(ap->blob_filename, ph, sizeof(ap->blob_filename));
	ap->timestamp = (uint64_t)lws_now_usecs();

	/*
	 * We need to set the metadata items for the post urlargs.  spm->url is
	 * something like "wss://warmcat.com/sai/builder"... we will send JSON
	 * on this connection first and that will be understood by the server
	 * as meaning the bulk data follows.
	 */

	if (lws_ss_set_metadata(h, "url", ns->spm->url, strlen(ns->spm->url)))
		lwsl_warn("%s: unable to set metadata\n", __func__);

	return lws_ss_client_connect(h) ? -1 : 0;
}

/*
 * We're finished with the nspawn / task one way or the other, specifically
 * all the stdwsi are closed and we reaped the lws_spawn_piped, but there's
 * still stuff we need to send out.  Give it some time then force destruction
 * of the task and reset the nspawn.
 */

/* cap on how long we let artifact uploads hold the ns alive */
#define SAIB_ARTIFACT_UPLOAD_MAX_US (10 * 60 * LWS_USEC_PER_SEC)

static void
saib_start_artifact_upload(struct sai_nspawn *ns)
{
	char filt[sizeof(ns->task->artifacts)], scandir[256], toolong = 0;
	struct lws_tokenize ts;
	uint8_t *p, *p1, *ps;
	lws_dir_glob_t g;
	int m;

	lwsl_notice("====== saib_start_artifact_upload START (ns=%p, uuid=%s, spm=%p) ======\n", 
		(void*)ns, ns->task ? ns->task->uuid : "null", (void*)ns->spm);

	if (!ns->spm) {
		lwsl_notice("%s: ns->spm is NULL, calling saib_task_destroy\n", __func__);
		saib_task_destroy(ns);
		return;
	}

	/*
	 * Let's look for any artifacts the saifile lists...
	 * they're done as globs so the package filenames or
	 * whatever may contain substrings like git commit hash
	 * without having to know it in the saifile.
	 *
	 * The file search context is the src/ dir under ns->inp,
	 * where the build steps run, so the globs are relative to
	 * the same dir the saifile's build commands are.
	 *
	 * We get a comma-separated list of globs possibly each
	 * with a path offset like "build/\*.rpm".  Let's parse
	 * out each in turn, and do an lws_dir at any path
	 * offset, matching on the remaining glob.
	 */

	lws_tokenize_init(&ts, ns->task->artifacts,
			  LWS_TOKENIZE_F_NO_INTEGERS |
			  LWS_TOKENIZE_F_NO_FLOATS |
			  LWS_TOKENIZE_F_SLASH_NONTERM |
			  LWS_TOKENIZE_F_DOT_NONTERM |
			  LWS_TOKENIZE_F_MINUS_NONTERM);

	m = 0;
	filt[0] = '\0';
	while ((ts.e = (int8_t)lws_tokenize(&ts)) >= 0) {
		switch (ts.e) {
		case LWS_TOKZE_ENDED:
			if (filt[0] || toolong)
				goto scan;
			break;
		case LWS_TOKZE_DELIMITER:
			if (*ts.token == ',')
				goto scan;
			/*
			 * The list is repo-controlled, keep every piece we
			 * gather within filt and terminated
			 */
			if (m + 1 >= (int)sizeof(filt)) {
				toolong = 1;
				break;
			}
			filt[m++] = *ts.token;
			filt[m] = '\0';
			break;
		case LWS_TOKZE_TOKEN:
			if (m + (int)ts.token_len >= (int)sizeof(filt)) {
				toolong = 1;
				break;
			}
			memcpy(&filt[m], ts.token, ts.token_len);
			m += (int)ts.token_len;
			filt[m] = '\0';
			break;
		}
		if (ts.e == LWS_TOKZE_ENDED)
			break;
		continue;
scan:
		/*
		 * The glob is repo-controlled all the way from .sai.json:
		 * its path part decides where we scan from, so it must stay
		 * inside the instance dir (no ".." components, absolute
		 * patterns, or windows drive / UNC shapes).
		 */

		if (toolong || !filt[0] || !sai_artifacts_pattern_safe(filt)) {
			lwsl_err("%s: ignoring artifact glob '%s' that is empty, "
				 "too long or escapes the build dir\n",
				 __func__, filt);
			saib_task_logf(ns->spm, ns, NULL, "Ignoring artifact "
				       "glob '%s': it is empty, too long or "
				       "escapes the build dir", filt);
			filt[0] = '\0';
			toolong = 0;
			m = 0;

			if (ts.e == LWS_TOKZE_ENDED)
				break;
			continue;
		}

		m = lws_snprintf(scandir, sizeof(scandir), "%ssrc%c",
				 ns->inp, csep);

		/*
		 * if the filter has a fully-defined subdir,
		 * append it to the start path
		 */

		ps = p1 = p = (uint8_t *)filt;
		while (*p) {
			if (*p == '/') {
				if (lws_ptr_diff(p, p1) + 2 <
					  (int)sizeof(scandir) - m) {
					memcpy(scandir + m, p1,
					   lws_ptr_diff_size_t(p, p1));
					m += lws_ptr_diff(p, p1);
					scandir[m] = '\0';
				} else
					break;
				p1 = p;
				ps = p + 1;
			}
			if (*p == '*')
				break;
			p++;
		}

		lwsl_notice("%s: scan path %s, filter %s\n", __func__,
				scandir, (const char *)ps);

		g.filter = (char *)ps;
		g.user = (void *)ns;
		g.cb = artifact_glob_cb;

		lws_dir(scandir, &g, lws_dir_glob_cb);

		filt[0] = '\0';
		m = 0;

		if (ts.e == LWS_TOKZE_ENDED)
			break;
	}

	if (!ns->count_artifacts) {
		lwsl_notice("%s: no artifacts, destroying ns now\n", __func__);
		/* no artifacts to hang around for... nuke the ns now */
		lws_sul_cancel(&ns->sul_cleaner);
		saib_task_destroy(ns);
	} else {
		lwsl_notice("%s: created / waiting on %d artifact uploads\n",
				__func__, ns->count_artifacts);

		/*
		 * The ns now lives until the last upload destroys it, not the
		 * 20s task grace timer... but keep a much longer hard cap so
		 * a stream stuck retrying can't pin the ns (and the builder's
		 * idle / power state) forever.
		 */

		lws_sul_schedule(builder.context, 0, &ns->sul_cleaner,
				 saib_sub_cleaner_cb,
				 SAIB_ARTIFACT_UPLOAD_MAX_US);
	}
}

void
saib_sul_task_cancel(struct lws_sorted_usec_list *sul)
{
	struct sai_nspawn *ns = lws_container_of(sul,
					struct sai_nspawn, sul_task_cancel);
	char s[64];
	int n;

	if (saib_pool_waiter_abort(ns) || saib_inputs_abort(ns))
		/* it never started, it was waiting for its pool or inputs */
		return;

	if (!ns->op || !ns->op->lsp)
		return;

	if (ns->user_killed && ns->erase_on_destroy)
		n = lws_snprintf(s, sizeof(s), "\xe2\x96\xa0 >saib> sai-server "
				 "stopped the build\n");
	else
	if (ns->user_killed)
		n = lws_snprintf(s, sizeof(s), "\xe2\x96\xa0 >saib> Build was manually killed\n");
	else
		if (ns->idle_yield)
			n = lws_snprintf(s, sizeof(s), ">saib> Stopping idle task...\n");
		else
			n = lws_snprintf(s, sizeof(s), ">saib> Cancelling...\n");
	saib_log_chunk_create(ns, s, (size_t)n, 3);

	lws_spawn_piped_kill_child_process(ns->op->lsp);
	if (!--ns->term_budget) {
		lwsl_err("%s: unable to kill child process -> destroying ns forcibly\n", __func__);
		ns->op->ns = NULL;
		ns->op = NULL;
		saib_task_destroy(ns);
		return;
	}

	lws_sul_schedule(ns->builder->context, 0, &ns->sul_task_cancel,
			 saib_sul_task_cancel, 500 * LWS_US_PER_MS);
}

int
saib_consider_allocating_task(struct sai_plat_server *spm, lws_struct_args_t *a,
			      const uint8_t *in, size_t len, int flags)
{
	char *p, mb[256], pur[128], ordinal_acc[SAI_BUILDER_INSTANCE_LIMIT],
		script_path[512];
	sai_plat_t *sp = NULL;
	struct sai_nspawn *ns;
	int n, en = 0, ml, fd;
	sai_task_t *task;

	task = (sai_task_t *)a->dest;
	task->ac_task_container = a->ac; /* bequeath lwsac responsibility */

	/*
	 * Server is requesting that a platform adopt a task...
	 *
	 * Multiple platforms may be using this connection to a given
	 * server so we have to disambiguate which platform he's
	 * tasking first.
	 */

	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1,
			builder.sai_plat_owner.head) {
	       sp = lws_container_of(d, sai_plat_t, sai_plat_list);

	       if (!strcmp(sp->platform, task->platform))
		       break;
	       sp = NULL;
	} lws_end_foreach_dll_safe(d, d1);

	if (!sp) {
		lwsl_err("%s: can't identify req task plat '%s'\n",
				__func__, task->platform);

		return 1;
	}

	/*
	 * For debugging, it's good to see what tasks are ongoing
	 */

	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1, sp->nspawn_owner.head) {
		struct sai_nspawn *xns = lws_container_of(d, struct sai_nspawn, list);

		lwsl_notice("%s: nspawn_census: %s\n", __func__,
			    xns->task ? xns->task->uuid : "(no task)");

	} lws_end_foreach_dll_safe(d, d1);
	lwsl_notice("%s:\n", __func__);

	/*
	 * store a copy of the toplevel ac used for the deserialization
	 * into the outer part of the c builder wrapper
	 */

	sp->deserialization_ac = a->ac;

	/*
	 * A task has build_step_count steps, numbered from 0.  Anything past
	 * that is not a step at all, and by the time we hear of it we've
	 * already deleted the job dir after the real last step.
	 */

	if (task->build_step_count &&
	    task->build_step >= task->build_step_count) {
		lwsl_warn("%s: server offered step %d of %d-step task %s, "
			  "refusing\n", __func__, task->build_step + 1,
			  task->build_step_count, task->uuid);
		if (saib_queue_task_status_update(sp, spm, task, 0,
						  SAI_TASK_REASON_DUPE)) {
			lwsl_notice("TRAP: saib_queue_task_status_update failed (DUPE)\n");
			return -1;
		}
		saib_reassess_idle_situation();

		return 0;
	}

	/*
	 * Are we willing to take this task step on?
	 *
	 * We may connect to multiple servers and it's asynchronous
	 * which server may have tasked us first, so it's not that
	 * unusual to reject a task the server thought we could have
	 * taken
	 */

	n = 0;
	ns = NULL;
	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1, sp->nspawn_owner.head) {
		struct sai_nspawn *xns = lws_container_of(d, struct sai_nspawn, list);

		if (xns->task && !strcmp(xns->task->uuid, task->uuid)) {
			lwsl_warn("%s: server offered task that's already running. State %d, artifacts %d, op %p\n",
				__func__, xns->state, xns->count_artifacts, xns->op);
			if (saib_queue_task_status_update(sp, spm, task, 0,
						      SAI_TASK_REASON_DUPE)) {
				lwsl_notice("TRAP: saib_queue_task_status_update failed (DUPE)\n");
				return -1;
			}
			saib_reassess_idle_situation();

			return 0;
		}

	} lws_end_foreach_dll_safe(d, d1);

	/*
	 * We're not already running it, let's consider accepting it
	 */

	if (task->idle) {
		if (saib_idletask_should_decline(sp))
			goto idle_decline;
	} else {
		/*
		 * Real work has been offered, so we're not idle: make way for
		 * it by stopping any idle tasks, whatever platform they're on
		 */
		builder.last_real_us = lws_now_usecs();
		saib_idletask_yield_all();
	}

	n = saib_can_accept_task(spm, task, sp);
	if (n) {
		if (task->idle)
			goto idle_decline;

		lwsl_warn("%s: builder rejects offered task\n", __func__);

		if (task->build_step > 0) {
			char vn[16];

			/*
			 * It's a later step of a task we started, the server
			 * keeps it for us and will offer it again.  Its job
			 * dir isn't abandoned however long we keep saying not
			 * yet, so don't let its hold lapse meanwhile.
			 */
			saib_task_jobdir_vn(vn, sizeof(vn), task->uuid);
			saib_jobdir_hold(vn, sp);
		}

		/*
		 * Refused for the size of the step rather than our own limits:
		 * the server's planner may have sized it, and wants to know
		 */
		if (saib_queue_task_status_update(sp, spm, task, 0, n == 2 ?
						  SAI_TASK_REASON_RESOURCES :
						  SAI_TASK_REASON_BUSY)) {
			lwsl_notice("TRAP: saib_queue_task_status_update failed (BUSY)\n");
			return -1;
		}
		saib_reassess_idle_situation();

		return 0;
	}

	/*
	 * We're going to accept the task.  Create the nspawn.
	 */

	ns = malloc(sizeof(*ns));
	if (!ns)
		return -1;

	memset(ns, 0, sizeof(*ns));
	ns->builder	= &builder;
	ns->sp		= sp;
	/*
	 * Bind the task and the server connection immediately: every failure
	 * path from here on wants to be able to say what went wrong in the
	 * task's own log, and nothing should ever see an nspawn on the list
	 * with no task.
	 */
	ns->task	= task;
	ns->spm		= spm;

	/*
	 * Find the lowest free ordinal and use that.  It doesn't
	 * have any meaning for us, but the project being built needs
	 * it in SAI_INSTANCE_IDX so ctest can use, eg, test ports
	 * that don't conflict with any other running instance.
	 */

	memset(ordinal_acc, 0, sizeof(ordinal_acc));
	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1, sp->nspawn_owner.head) {
		struct sai_nspawn *xns = lws_container_of(d, struct sai_nspawn, list);

		assert(xns->instance_ordinal < (int)sizeof(ordinal_acc));
		ordinal_acc[xns->instance_ordinal] = 1;
	} lws_end_foreach_dll_safe(d, d1);

	for (n = 0; n < (int)sizeof(ordinal_acc); n++)
		if (ordinal_acc[n] == 0) {
			ns->instance_ordinal = n;
			break;
		}


	lws_dll2_add_tail(&ns->list, &sp->nspawn_owner);
	saib_reassess_idle_situation();

	/*
	 * If we're using sai-device, sort out the log proxy
	 * information
	 */

	if (strstr(task->script, "sai-device")) {
		lws_strncpy(pur, sp->name, sizeof(pur));
		lws_filename_purify_inplace(pur);
		p = pur;
		while ((p = strchr(p, '/')))
			*p = '_';

		lws_snprintf(ns->slp_control.sockpath,
				sizeof(ns->slp_control.sockpath),
#if defined(__linux__)
				UDS_PATHNAME_LOGPROXY".%s.saib",
#else
				UDS_PATHNAME_LOGPROXY"/%s.saib",
#endif
				task->uuid);

		ns->slp_control.ns = ns;
		ns->slp_control.log_channel_idx = 3;

		if (saib_create_listen_uds(builder.context, &ns->slp_control,
					&ns->vhosts[0])) {
			saib_task_logf(spm, ns, NULL,
				       "Unable to create the sai-device control "
				       "log proxy socket %s",
				       ns->slp_control.sockpath);
			goto bail;
		}

		for (n = 0; n < (int)LWS_ARRAY_SIZE(ns->slp); n++) {
			lws_snprintf(ns->slp[n].sockpath,
					sizeof(ns->slp[n].sockpath),
#if defined(__linux__)
					UDS_PATHNAME_LOGPROXY".%s.tty%d",
#else
					UDS_PATHNAME_LOGPROXY"/%s.tty%d",
#endif
					task->uuid, n);

			ns->slp[n].ns = ns;
			ns->slp[n].log_channel_idx = n + 4;

			if (saib_create_listen_uds(builder.context, &ns->slp[n],
						&ns->vhosts[n + 1])) {
				saib_task_logf(spm, ns, NULL,
					       "Unable to create the sai-device "
					       "tty%d log proxy socket %s",
					       n, ns->slp[n].sockpath);
				goto bail;
			}
		}
	}

	lws_strncpy(ns->fsm.distro, task->platform,
		    sizeof(ns->fsm.distro));
	lws_filename_purify_inplace(ns->fsm.distro);
	p = ns->fsm.distro;
	while ((p = strchr(p, '/')))
		*p = '_';

	/*
	 * unique for remote server name ("warmcat"),
	 * project name ("libwebsockets")
	 */

	ns->server_name		= spm->name;
	ns->project_name	= task->repo_name;
	ns->ref			= sai_get_ref(task->git_ref);
	ns->hash		= task->git_hash;
	ns->git_repo_url	= task->git_repo_url;

	/* ns->task / ns->spm were bound when the nspawn was created */

	if (!ns->task->build_step) {
		ns->spins	= 0;
		ns->user_cancel = 0;
		ns->us_cpu_user = 0;
		ns->us_cpu_sys	= 0;
		ns->worst_mem	= 0;
		ns->worst_stg	= 0;


		/*
		 * If it's the first step, log some preamble info
		 */
		saib_log_chunk_create(ns, ">saib>\n", 7, 3);
		saib_log_chunk_create(ns, ">saib>\n", 7, 3);
		saib_log_chunk_create(ns, ">saib>\n", 7, 3);

		ml = lws_snprintf(mb, sizeof(mb),
				  ">saib> Sai Builder Version: %s, lws: %s\n",
				  SAI_BUILD_INFO, lws_get_library_version());
		saib_log_chunk_create(ns, mb, (unsigned int)ml, 3);

		/*
		 * What this builder thinks the time is, so a log whose times
		 * don't line up with the server's can be told apart from a
		 * builder whose clock is off
		 */
		{
			time_t now = time(NULL);
			char date[48];

			if (lws_http_date_render_from_unix(date, sizeof(date),
							   &now))
				lws_strncpy(date, "?", sizeof(date));

			ml = lws_snprintf(mb, sizeof(mb),
					  ">saib> Builder wallclock: %s "
					  "(unix %llu)\n", date,
					  (unsigned long long)now);
			saib_log_chunk_create(ns, mb, (unsigned int)ml, 3);
		}
	}

	saib_log_chunk_create(ns, ">saib>\n", 7, 3);
	ml = lws_snprintf(mb, sizeof(mb),
			  ">saib> Starting task step %d ===>\n",
			  ns->task->build_step + 1);

	saib_log_chunk_create(ns, mb, (unsigned int)ml, 3);

	saib_set_ns_state(ns, NSSTATE_INIT);

#if defined(__linux__)
	ns->fsm.layers[0] = "base";
	ns->fsm.layers[1] = "env";
#endif

	lws_snprintf(ns->fsm.ovname, sizeof(ns->fsm.ovname), "%s", task->uuid);

	n = lws_snprintf(ns->inp, sizeof(ns->inp), "%s%c",
			 builder.home, csep);

	n += lws_snprintf(ns->inp + n, sizeof(ns->inp) - (unsigned int)n, "jobs%c",
			csep);

	if (mkdir(ns->inp, 0755) && errno != EEXIST) {
		en = errno;
		lwsl_err("%s: mkdir %s -> errno %d\n", __func__, ns->inp, en);
		goto ebail;
	}

	/*
	 * From the uuid itself, as everything else naming the job dir does:
	 * ovname has room for only 63 of its 64 chars
	 */
	saib_task_jobdir_vn(ns->inp_vn, sizeof(ns->inp_vn), task->uuid);

	/*
	 * Renew the hold on the job dir for as long as this task has steps
	 * running or pending on us
	 */
	saib_jobdir_hold(ns->inp_vn, ns->sp);

	n += lws_snprintf(ns->inp + n, sizeof(ns->inp) - (unsigned int)n, "%s%c",
			  ns->inp_vn, csep);
	if (mkdir(ns->inp, 0755) && errno != EEXIST) {
		en = errno;
		lwsl_err("%s: mkdir %s -> errno %d\n", __func__, ns->inp, en);

		goto ebail;
	}

	/*
	 * Create a pending upload dir to mv artifacts into while
	 * we get on with the next job.
	 */
	lws_snprintf(ns->inp + n, sizeof(ns->inp) - (unsigned int)n,
			"../.sai-uploads");

	if (mkdir(ns->inp, 0755) && errno != EEXIST) {
		en = errno;
		lwsl_err("%s: mkdir %s -> errno %d\n", __func__, ns->inp, en);

		goto ebail;
	}

	/*
	 * Snip that last bit off so ns->inp is the fully qualified
	 * builder instance base dir
	 */

	ns->inp[n] = '\0';


#if !defined(WIN32)
	/* create git_helper.sh */
	lws_snprintf(script_path, sizeof(script_path), "%s%cgit_helper.sh",
			ns->inp, csep);
	fd = open(script_path, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	if (fd < 0) {
		saib_task_logf(spm, ns, NULL,
			       "Unable to create %s: errno %d (%s)",
			       script_path, errno, strerror(errno));
		goto bail;
	}

	if ((size_t)write(fd, git_helper_sh, strlen(git_helper_sh)) != strlen(git_helper_sh)) {
		en = errno;
		close(fd);
		saib_task_logf(spm, ns, NULL,
			       "Unable to write %s: errno %d (%s)",
			       script_path, en, strerror(en));
		goto bail;
	}
	close(fd);
#else
	/* create git_helper.bat */
	lws_snprintf(script_path, sizeof(script_path), "%s%cgit_helper.bat",
			ns->inp, csep);
	if (_sopen_s(&fd, script_path, _O_CREAT | _O_TRUNC | _O_WRONLY,
			_SH_DENYNO, _S_IWRITE))
		fd = -1;
	if (fd < 0) {
		saib_task_logf(spm, ns, NULL,
			       "Unable to create %s: errno %d (%s)",
			       script_path, errno, strerror(errno));
		goto bail;
	}

	if ((size_t)write(fd, git_helper_bat, (unsigned int)strlen(git_helper_bat)) != strlen(git_helper_bat)) {
		en = errno;
		close(fd);
		saib_task_logf(spm, ns, NULL,
			       "Unable to write %s: errno %d (%s)",
			       script_path, en, strerror(en));
		goto bail;
	}
	close(fd);
#endif

	saib_set_ns_state(ns, NSSTATE_EXECUTING_STEPS);

	ns->user_cancel		= 0;
	ns->spins		= 0;

	if (saib_pool_attach(ns))
		goto bail;

	/*
	 * If it's the first step of a task that runs after another, the step
	 * is spawned once we fetched that one's artifacts, see b-inputs.c.
	 * If the task has a pool we haven't pulled lately, it's spawned once
	 * we did (or gave up), see b-pool.c
	 */

	n = saib_inputs_defer_spawn(ns);
	if (n < 0)
		goto bail;

	if (!n && !saib_pool_defer_spawn(ns) && saib_spawn_script(ns)) {
		lwsl_err("%s: saib_spawn_script failed\n", __func__);
		goto bail;
	}

	/*
	 * We accepted the task
	 */

	task->started = (uint64_t)lws_now_secs();

	/*
	 * Remember what we reserved on the ns itself, so the destroy gives back
	 * exactly this and nothing at all for an ns that failed before getting
	 * here
	 */

	ns->res_ram_kib			 = task->est_peak_mem_kib;
	ns->res_disk_kib		 = task->est_disk_kib;
	builder.ram_reserved_kib	+= ns->res_ram_kib;
	builder.disk_reserved_kib	+= ns->res_disk_kib;

	/*
	 * An ephemeral builder is for one task, or one event: this one, now
	 * we took it.  Locking on the first offer instead, before the checks
	 * above, had a one-shot VM that refused that offer for its memory
	 * refusing everything else as "affinity locked" to a task it never
	 * ran, then leaving with nothing done, every boot.
	 */

	if (builder.one_shot_active && !builder.one_shot_task_uuid[0]) {
		lws_strncpy(builder.one_shot_task_uuid, task->uuid,
			    sizeof(builder.one_shot_task_uuid));
		lwsl_notice("%s: locked one-shot affinity to task %s\n",
			    __func__, builder.one_shot_task_uuid);
	}

	if (builder.event_affinity_active && !builder.event_affinity[0]) {
		lws_strncpy(builder.event_affinity, task->event_uuid,
			    sizeof(builder.event_affinity));
		lwsl_notice("%s: locked affinity to event %s\n",
			    __func__, builder.event_affinity);
	}

	if (saib_queue_task_status_update(sp, spm, task, 0, SAI_TASK_REASON_ACCEPTED))
		goto bail;

#if defined(__APPLE__)
	saib_wakelock();
#endif

	return 0;

idle_decline:
	/*
	 * Unlike BUSY, this doesn't tell the server we can't take real tasks
	 */
	lwsl_notice("%s: declining idle task %s\n", __func__, task->uuid);
	if (saib_queue_task_status_update(sp, spm, task, 0,
					  SAI_TASK_REASON_IDLE_DECLINED))
		return -1;
	saib_reassess_idle_situation();

	return 0;

ebail:
	saib_task_logf(spm, ns, NULL,
		       "Unable to create the job dir %s: errno %d (%s)",
		       ns->inp, en, strerror(en));

bail:
	/*
	 * We are about to report this step as failed with nothing in the log to
	 * say why, unless one of the paths that got us here already did.  These
	 * builders are often transient VMs, so the local log is no help after
	 * the fact.
	 */
	saib_task_logf(spm, ns, NULL,
		       "Builder %s could not start step %d, failing the task",
		       sp->name, ns->task ? ns->task->build_step + 1 : 0);

	saib_set_ns_state(ns, NSSTATE_FAILED);
	saib_task_grace(ns);

	return 1;
}
