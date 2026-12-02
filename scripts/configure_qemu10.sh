#!/bin/bash
./configure --target-list="riscv64-softmmu" \
	--extra-cflags="-O2" \
	--disable-alsa --disable-bpf --disable-bzip2 --disable-containers \
	--disable-coreaudio --disable-curl --disable-dbus-display \
	--disable-docs --disable-dsound --disable-jack --disable-libssh \
	--disable-linux-aio --disable-linux-io-uring --disable-netmap \
	--disable-oss --disable-pa --disable-sdl --disable-selinux \
	--disable-vde --disable-vhost-user-blk-server --disable-vnc-jpeg \
	--disable-png --disable-vnc-sasl --enable-slirp --enable-tools \
	--disable-guest-agent --enable-system --enable-fdt \
	--disable-linux-user --enable-virtfs --enable-cap-ng --disable-libusb \
	--enable-tpm \
	--enable-tpm
