#!/bin/bash
# Build the lockstep bisection runner against the oldbox core + z86 model.
set -e
cd ~/work/oldbox
VROOT=$HOME/work/verilator-install/share/verilator
g++ -std=c++20 -O2 -Isrc -I. -Iz86 -Ibuild-z86/z86_model \
    -I$VROOT/include -I$VROOT/include/vltstd \
    temp/z86_lockstep.cpp -o temp/z86_lockstep \
    build-z86/liboldbox_core.a build-z86/z86_model/libz86model.a
echo built: temp/z86_lockstep
