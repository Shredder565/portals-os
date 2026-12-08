Portals VM for VirtualBox (Windows)
===================================

WARNING: Portals is in early development and not meant to be used.
Only run it in this virtual machine.

1. Install VirtualBox 7 from https://www.virtualbox.org if you don't have it.
2. Unzip this folder anywhere (for example, your Desktop).
3. Double-click "Portals VM.bat".
   It downloads the newest Portals ISO into your user folder\Portals,
   creates a VM called "Portals OS" and starts it.
   The first time, it asks your name and an optional password, then installs
   Portals into the VM by itself (10-20 minutes) and restarts it. Don't click
   anything in the VM window while it works; this window shows the progress.

Later, double-click "Portals VM.bat" again to fetch a newer ISO; your installed
system is kept. To start over with a clean VM, open PowerShell in this folder
and run:  powershell -ExecutionPolicy Bypass -File portals-vm.ps1 -Fresh

Your existing hand-made VirtualBox VMs are not touched.
