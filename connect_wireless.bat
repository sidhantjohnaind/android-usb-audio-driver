@echo off
echo Connecting to Wireless ADB (192.168.29.2:5555)...
"D:\android-sdk\platform-tools\adb.exe" connect 192.168.29.2:5555
"D:\android-sdk\platform-tools\adb.exe" devices
pause
