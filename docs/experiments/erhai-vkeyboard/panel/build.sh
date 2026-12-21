#!/bin/sh
set -eu
cd "$(dirname "$0")"
clang -fobjc-arc -Wall -Wextra -Werror -framework Cocoa -framework CoreGraphics -I. -I../../../../drivers/common/include Panel.m -o Panel
./Panel --test
