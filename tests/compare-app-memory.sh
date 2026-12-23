# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
sw_vers() { echo fixture; }
sysctl() { echo 17179869184; }
vm_stat() {
    echo "Mach Virtual Memory Statistics: (page size of $size bytes)"
    echo "Anonymous pages: 131072."
    echo "Pages purgeable: 65536."
    echo "Pages wired down: 256."
    echo "Pages occupied by compressor: 128."
}
ps() {
    echo '101 /private/example/ChatGPT.app/Contents/MacOS/ChatGPT'
    echo '102 /private/example/ChatGPT.app/Contents/Codex Helper (Renderer)'
    echo '103 /private/example/Other.app/Contents/MacOS/Other'
}
top() {
    echo '101 10M 1M 3 ChatGPT'
    echo '102 512K 0B 2 Codex'
    echo '103 1G 0B 1 Other'
}
for size in 4096 16384; do
    report=$(source tools/compare-app-memory.sh)
    [[ "$report" == *"app_est=$((size / 16)).0 "* ]]
    [[ "$report" == *'count=2 MEM_MiB=10.5 CMPRS_MiB=1.0 threads=5'* ]]
    [[ "$report" == *'ChatGPT/renderer'* && "$report" != *'/private/example'* ]]
done
