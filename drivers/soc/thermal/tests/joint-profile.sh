#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Manual device check after flashing. Run as root with the CPU governor active.
set -eu
joint=kern.erhai_power.profile
prime=kern.erhai_cpu.power_profile
fast=machdep.sm8750_gpu_fast_down
deadline=machdep.sm8750_gpu_deadline_boost
read_value() { /usr/sbin/sysctl -n "$1"; }
expect() {
    actual=$(read_value "$1")
    if [ "$actual" != "$2" ]; then
        echo "$1 expected $2, read $actual" >&2
        return 1
    fi
}
expect kern.erhai_cpu.mode 2
initial=$(read_value "$joint")
cpu=$(read_value "$prime")
gpu=$(read_value "$fast")
boost=$(read_value "$deadline")
rails=$(read_value kern.erhai_power.startup_rails)
restore() {
    /usr/sbin/sysctl "$prime=$cpu" "$fast=$gpu" "$deadline=$boost"
    expect "$prime" "$cpu"
    expect "$fast" "$gpu"
    expect "$deadline" "$boost"
    expect "$joint" "$initial"
}
trap restore EXIT
trap 'exit 1' HUP INT TERM
for preset in 1 2 3 0 3 1; do
    /usr/sbin/sysctl "$joint=$preset"
    expect "$joint" "$preset"
    if [ "$preset" = 0 ]; then
        expect "$prime" 0
        expect "$fast" 0
    else
        expect "$prime" 4
        expect "$fast" 1
    fi
    expect "$deadline" "$preset"
    expect kern.erhai_power.startup_rails "$rails"
done
if /usr/sbin/sysctl "$joint=4"; then exit 1; fi
expect "$joint" 1
/usr/sbin/sysctl "$fast=0"
expect "$joint" -1
