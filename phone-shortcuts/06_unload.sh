#!/system/bin/sh
if [ -e /proc/uid_speed ]; then
  echo "off force" > /proc/uid_speed
  rmmod uid_speed
fi
am force-stop com.lkm.uidspeed 2>/dev/null || true
echo "uid_speed unloaded and overlay stopped"
