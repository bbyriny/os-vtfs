#!/bin/bash
set -e

cd "$(dirname "$0")"

make clean
make
sudo insmod vtfs.ko
sudo mkdir -p /mnt/vtfs
sudo mount -t vtfs "privet" /mnt/vtfs