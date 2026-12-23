#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only snapshot. Keep paths and command arguments out of the output.
set -euo pipefail
export LC_ALL=C
echo "macOS $(sw_vers -productVersion) $(sw_vers -buildVersion) $(uname -m)"
for app in ChatGPT Codex "Clash Verge" "Google Chrome" WeChat; do
    plist="/Applications/$app.app/Contents/Info.plist"
    if [[ -r "$plist" ]]; then
        echo "$app $(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$plist" 2>/dev/null || echo unknown)"
    fi
done
vm_stat | awk -v ram="$(sysctl -n hw.memsize)" '
NR==1 {page=$(NF-1); m=page/1048576}
{gsub(/[.]/,"",$NF)}
/^Anonymous pages:/ {a=$NF}
/^Pages purgeable:/ {p=$NF}
/^Pages wired down:/ {w=$NF}
/^Pages occupied by compressor:/ {c=$NF}
/^Pages stored in compressor:/ {s=$NF}
/^File-backed pages:/ {f=$NF}
/^Swapins:/ {si=$NF}
/^Swapouts:/ {so=$NF}
END {
 if (!page || !a || !w || !ram || a+0<p+0) exit 1
 app=(a+0>p+0?a-p:0); used=app+w+c
 printf "page_bytes=%d RAM_MiB=%.1f used_est_MiB=%.1f (%.1f%%) app_est=%.1f wired=%.1f compressed=%.1f\n",page,ram/1048576,used*m,100*used*page/ram,app*m,w*m,c*m
 printf "file_backed_MiB=%.1f purgeable=%.1f compressor_logical=%.1f swapin_pages=%d swapout_pages=%d\n",f*m,p*m,s*m,si,so
}'
sysctl vm.swapusage
{
    ps -A -o pid=,comm=
    echo __TOP__
    top -l 1 -o mem -stats pid,mem,cmprs,threads,command
} | awk '
function mib(x, u) {
 sub(/[+-]$/,"",x); u=substr(x,length(x))
 return x*(u=="G"?1024:u=="M"?1:u=="K"?1/1024:1/1048576)
}
$0=="__TOP__" {ready=1;next}
!ready {
 id=$1
 if (/\/ChatGPT[.]app\//) g="ChatGPT"
 else if (/\/Codex[.]app\//) g="Codex"
 else if (/\/Google Chrome[.]app\//) g="Chrome"
 else if (/\/WeChat[.]app\/|\/WeChatAppEx/) g="WeChat"
 else if (/\/Clash Verge[.]app\/|\/verge-mihomo$/) g="Clash"
 else if (/\/WindowServer$/) g="WindowServer"
 else if (/\/ErhaiStatus$|\/ErhaiVKeyboard$|\/SogouInput$/) {g=$0;sub(/^.*\//,"",g)}
 else if (/\/com.apple.WebKit[.]/) g="WebKit-unassigned"
 else if (/\/codex$/) g="codex-unassigned"
 else next
 group[id]=g
 role[id]=/Renderer/?"renderer":/GPU/?"gpu":/Codex|\/codex$/?"codex":/Helper/?"helper":"other"
 next
}
$1 in group && $2 ~ /^[0-9]/ {
 g=group[$1]; r=g "/" role[$1]
 for(i=0;i<2;i++){k=i?r:g; n[k]++; mem[k]+=mib($2); comp[k]+=mib($3); th[k]+=$4}
}
END {
 if(!length(n)) exit 1
 for(k in n) printf "%-28s count=%d MEM_MiB=%.1f CMPRS_MiB=%.1f threads=%d\n",k,n[k],mem[k],comp[k],th[k]
}' | sort
