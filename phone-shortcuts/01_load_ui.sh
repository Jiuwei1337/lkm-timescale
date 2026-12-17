#!/system/bin/sh
if [ ! -e /proc/uid_speed ]; then
  insmod /data/1/uid_speed.ko
fi
am start -n com.lkm.uidspeed/.MainActivity
am start-foreground-service -n com.lkm.uidspeed/.OverlayService -a SHOW
