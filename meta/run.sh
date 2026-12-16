#!/bin/bash
# SPDX-License-Identifier: 0BSD
scriptdir="$(dirname "$0")"
cd "$scriptdir"
cd ..

source meta/env.sh

mkdir -p logs

DISPLAY_ARGS=""
CORES=4
AUDIO_ARGS=""
AUDIO_WAV="./logs/audio_out.wav"
AUDIO_OUT_DRIVER="pipewire"
MACHINE_ARGS="-machine kernel_irqchip=on"
NIC_DRIVER="virtio-net"
NETDEV="user,id=n0"
for arg in "$@"; do
	case "$arg" in
	--headless|-headless)
		DISPLAY_ARGS="-display none"
		;;
	--iommu|-iommu)
		MACHINE_ARGS="-machine q35,kernel_irqchip=on -device intel-iommu,intremap=off"
		;;
	--cores=*)
		CORES="${arg#--cores=}"
		;;
	--audio|-audio)
		AUDIO_ARGS="-audiodev wav,id=snd0,path=$AUDIO_WAV,out.frequency=48000,out.channels=2,out.format=s16 -device AC97,audiodev=snd0"
		mkdir -p ./logs
		rm -f "$AUDIO_WAV"
		;;
	--audio=*)
		AUDIO_WAV="${arg#--audio=}"
		AUDIO_ARGS="-audiodev wav,id=snd0,path=$AUDIO_WAV,out.frequency=48000,out.channels=2,out.format=s16 -device AC97,audiodev=snd0"
		mkdir -p "$(dirname "$AUDIO_WAV")"
		rm -f "$AUDIO_WAV"
		;;
	--audio-out|-audio-out)
		AUDIO_ARGS="-audiodev $AUDIO_OUT_DRIVER,id=snd0 -device AC97,audiodev=snd0"
		;;
	--audio-out=*)
		AUDIO_OUT_DRIVER="${arg#--audio-out=}"
		AUDIO_ARGS="-audiodev $AUDIO_OUT_DRIVER,id=snd0 -device AC97,audiodev=snd0"
		;;
	--nic=*)
		NIC_DRIVER="${arg#--nic=}"
		;;
	--tap=*)
		TAP_DEVICE="${arg#--tap=}"
		NETDEV="tap,id=n0,ifname=$TAP_DEVICE,script=no,downscript=no"
		;;
	esac
done
SMP_ARGS="-smp $CORES,sockets=1,cores=$CORES,threads=1,maxcpus=$CORES"

$QEMU -enable-kvm -cpu qemu64,+invtsc $MACHINE_ARGS $SMP_ARGS -no-reboot -no-shutdown -m 2G $DISPLAY_ARGS $AUDIO_ARGS\
	-chardev stdio,id=char0,logfile=$LOG_FILE,signal=off \
	-device virtio-keyboard-pci -device virtio-mouse-pci \
	-serial chardev:char0 \
	-drive id=disk,file=$DISK_IMG,if=none \
	-device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0 \
	-drive id=cd,file=$ISO_FILE,if=none,media=cdrom,format=raw \
	-netdev $NETDEV -vga none -device virtio-gpu \
	-device ide-cd,drive=cd,bus=ahci.1,bootindex=0 \
	-object filter-dump,maxlen=1024000,id=id,netdev=n0,file=./logs/netout \
	-device $NIC_DRIVER,netdev=n0,mac=00:ff:00:11:11:11 -s
