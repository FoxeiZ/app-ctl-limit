# shellcheck disable=SC2034
SKIPUNZIP=1

DEBUG=@DEBUG@
SONAME=@SONAME@
SUPPORTED_ABIS="@SUPPORTED_ABIS@"

if [ "$BOOTMODE" ] && [ "$KSU" ]; then
  ui_print "- Installing from KernelSU app"
  ui_print "- KernelSU version: $KSU_KERNEL_VER_CODE (kernel) + $KSU_VER_CODE (ksud)"
  if [ "$(which magisk)" ]; then
    ui_print "*********************************************************"
    ui_print "! Multiple root implementation is NOT supported!"
    ui_print "! Please uninstall Magisk before installing Zygisk Throttler"
    abort    "*********************************************************"
  fi
elif [ "$BOOTMODE" ] && [ "$APATCH" ]; then
  ui_print "- Installing from APatch app"
  if [ "$APATCH_VER_CODE" ]; then
    ui_print "- APatch version: $APATCH_VER_CODE"
  fi
elif [ "$BOOTMODE" ] && [ "$MAGISK_VER_CODE" ]; then
  ui_print "- Installing from Magisk app"
else
  ui_print "*********************************************************"
  ui_print "! Install from recovery is not supported"
  ui_print "! Please install from KernelSU, APatch, or Magisk app"
  abort    "*********************************************************"
fi

# check architecture
support=false
for abi in $SUPPORTED_ABIS
do
  if [ "$ARCH" == "$abi" ]; then
    support=true
  fi
done
if [ "$support" == "false" ]; then
  abort "! Unsupported platform: $ARCH"
else
  ui_print "- Device platform: $ARCH"
fi

ui_print "- Extracting verify.sh"
unzip -o "$ZIPFILE" 'verify.sh' -d "$TMPDIR" >&2
if [ ! -f "$TMPDIR/verify.sh" ]; then
  ui_print "*********************************************************"
  ui_print "! Unable to extract verify.sh!"
  ui_print "! This zip may be corrupted, please try downloading again"
  abort    "*********************************************************"
fi
. "$TMPDIR/verify.sh"
extract "$ZIPFILE" 'customize.sh'  "$TMPDIR/.vunzip"
extract "$ZIPFILE" 'verify.sh'     "$TMPDIR/.vunzip"
extract "$ZIPFILE" 'sepolicy.rule' "$TMPDIR"

ui_print "- Extracting module files"
extract "$ZIPFILE" 'module.prop'     "$MODPATH"
extract "$ZIPFILE" 'post-fs-data.sh' "$MODPATH"
extract "$ZIPFILE" 'service.sh'      "$MODPATH"
extract "$ZIPFILE" 'uninstall.sh'    "$MODPATH"
mv "$TMPDIR/sepolicy.rule" "$MODPATH"

VERSION=$(grep_prop version "$MODPATH/module.prop")
ui_print "- Installing $SONAME $VERSION"

HAS32BIT=false
if [ -n "$(getprop ro.product.cpu.abilist32)" ] || [ -n "$(getprop ro.system.product.cpu.abilist32)" ]; then
  HAS32BIT=true
fi

mkdir "$MODPATH/zygisk"

has_file_in_zip() {
  unzip -l "$ZIPFILE" "$1" 2>/dev/null | grep -F "$1" >/dev/null 2>&1
}

if [ "$ARCH" = "x86" ] || [ "$ARCH" = "x64" ]; then
  if [ "$HAS32BIT" = true ] && has_file_in_zip "lib/x86/lib$SONAME.so"; then
    ui_print "- Extracting x86 libraries"
    extract "$ZIPFILE" "lib/x86/lib$SONAME.so" "$MODPATH/zygisk/" true
    mv "$MODPATH/zygisk/lib$SONAME.so" "$MODPATH/zygisk/x86.so"
  fi

  if has_file_in_zip "lib/x86_64/lib$SONAME.so"; then
    ui_print "- Extracting x64 libraries"
    extract "$ZIPFILE" "lib/x86_64/lib$SONAME.so" "$MODPATH/zygisk" true
    mv "$MODPATH/zygisk/lib$SONAME.so" "$MODPATH/zygisk/x86_64.so"
  fi
else
  if [ "$HAS32BIT" = true ] && has_file_in_zip "lib/armeabi-v7a/lib$SONAME.so"; then
    extract "$ZIPFILE" "lib/armeabi-v7a/lib$SONAME.so" "$MODPATH/zygisk" true
    mv "$MODPATH/zygisk/lib$SONAME.so" "$MODPATH/zygisk/armeabi-v7a.so"
  fi

  if has_file_in_zip "lib/arm64-v8a/lib$SONAME.so"; then
    ui_print "- Extracting arm64 libraries"
    extract "$ZIPFILE" "lib/arm64-v8a/lib$SONAME.so" "$MODPATH/zygisk" true
    mv "$MODPATH/zygisk/lib$SONAME.so" "$MODPATH/zygisk/arm64-v8a.so"
  fi
fi

ui_print "- Extracting zctl CLI binary"
mkdir -p "$MODPATH/system/bin"
extract "$ZIPFILE" "bin/arm64-v8a/zctl" "$MODPATH/system/bin" true

ui_print "- Extracting ShadowHook helper library"
mkdir -p "$MODPATH/system/lib64"
if has_file_in_zip "lib/arm64-v8a/libshadowhook_nothing.so"; then
  extract "$ZIPFILE" "lib/arm64-v8a/libshadowhook_nothing.so" "$MODPATH/system/lib64" true
fi
if [ "$HAS32BIT" = true ]; then
  mkdir -p "$MODPATH/system/lib"
  if has_file_in_zip "lib/armeabi-v7a/libshadowhook_nothing.so"; then
    extract "$ZIPFILE" "lib/armeabi-v7a/libshadowhook_nothing.so" "$MODPATH/system/lib" true
  fi
fi

ui_print "- Configuring public libraries for ShadowHook"
mkdir -p "$MODPATH/system/etc"
if [ -f "/system/etc/public.libraries.txt" ]; then
  cp /system/etc/public.libraries.txt "$MODPATH/system/etc/public.libraries.txt"
  if ! grep -q "libshadowhook_nothing.so" "$MODPATH/system/etc/public.libraries.txt"; then
    if [ -s "$MODPATH/system/etc/public.libraries.txt" ] && [ -n "$(tail -c 1 "$MODPATH/system/etc/public.libraries.txt")" ]; then
      printf '\n' >> "$MODPATH/system/etc/public.libraries.txt"
    fi
    printf '%s\n' "libshadowhook_nothing.so nopreload" >> "$MODPATH/system/etc/public.libraries.txt"
  fi
fi

ui_print "- Checking configuration file"
if [ -f "/data/adb/modules/zygisk_throttler/config.json" ]; then
  ui_print "- Preserving existing config.json"
  cp -p "/data/adb/modules/zygisk_throttler/config.json" "$MODPATH/config.json"
elif [ -f "$MODPATH/config.json" ]; then
  ui_print "- Config already in module"
else
  ui_print "- Installing default config.json"
  extract "$ZIPFILE" "config.json" "$MODPATH" true
fi
chmod 0644 "$MODPATH/config.json"

ui_print "- Setting permissions"
set_perm_recursive "$MODPATH" 0 0 0755 0644
if [ -f "$MODPATH/system/bin/zctl" ]; then
  set_perm "$MODPATH/system/bin/zctl" 0 0 0755
fi
