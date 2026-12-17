#!/system/bin/sh
if [ ! -e /proc/uid_speed ]; then
  insmod /data/1/uid_speed.ko
fi
sh /data/1/uid_speed_ctl.sh fg 2.0
