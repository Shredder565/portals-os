# a package is reinstalled while a running program has its DLL loaded (pip renames the file in use)
import subprocess, sys, markupsafe._speedups as m
r = subprocess.run([sys.executable, '-m', 'pip', 'install', '--force-reinstall', '--no-deps', '-q', 'markupsafe'], capture_output=True, text=True)
print('reinstall', r.returncode, r.stderr[-600:])
print('still works', m._escape_inner('<') if hasattr(m, '_escape_inner') else 'yes')
r = subprocess.run([sys.executable, '-c', 'import markupsafe._speedups as s, markupsafe; print(markupsafe.escape("<new>"))'], capture_output=True, text=True)
print('new one', r.stdout.strip(), r.stderr[-300:])
