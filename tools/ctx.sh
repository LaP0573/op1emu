#!/bin/sh
# ctx.sh ADDR [BEFORE] [AFTER]: the firmware's code around an address (stock records; read, keep out of git)
R=../research/meter/rec
A=$(printf "%d" $1); B=${2:-48}; C=${3:-16}
/opt/homebrew/bin/python3.12 -I ../tools/bfin_sweep.py $R $(printf "0x%x 0x%x" $((A-B)) $((A+C))) | grep -v "^=="
