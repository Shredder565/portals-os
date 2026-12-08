@echo off
rem Sets up (or updates) the "Portals OS" VirtualBox VM with the newest Portals ISO.
rem WARNING: Portals is in early development and not meant to be used.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0portals-vm.ps1" %*
