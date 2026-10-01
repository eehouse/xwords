#!/bin/bash

set -e -u
NLOOPS=1
PARAMS=""

DIR=$(dirname $0)

usage() {
    [ $# -eq 0 ] || echo "Error: $1"
	echo "usage: $0 [--nloops <int>] [param-for-script]*"
	echo "run netGamesTest.py <nloops> times with supplied args"
	exit 1
}

while [ $# -gt 0 ]; do
	case $1 in
		--nloops)
			shift
			NLOOPS=$1
			;;
		--help)
			usage
			;;
		*) PARAMS="$PARAMS $1"
		   ;;
	esac
	shift
done

COUNTER=0
while [ $COUNTER -lt $NLOOPS ]; do
	$DIR/netGamesTest.py $PARAMS || break
	COUNTER=$((COUNTER+1))
	echo "Run $COUNTER of $NLOOPS successful"
    echo ""
done
