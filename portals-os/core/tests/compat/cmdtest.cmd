@echo off
rem what make, ninja and npm need from the command interpreter
setlocal
echo args %1 %~2
if "%1"=="one" (echo first is one) else echo wrong
if not exist nosuchfile echo no file
for %%f in (a b c) do echo item %%f
for /l %%i in (1,1,3) do (
  echo loop %%i
  if %%i==2 echo two
)
call :sub x y
echo after sub rc=%ERRORLEVEL%
set /a N=2+3*4
echo N=%N%
goto end
echo skipped
:sub
echo in sub %1 %2
exit /b 5
:end
cd C:\
echo out> CMDT.TXT
echo more>> CMDT.TXT
type CMDT.TXT | pipeio upper
(echo grouped & echo both) > CMDT.TXT
type CMDT.TXT
nosuchprogram 2> CMDT.TXT || echo failed
type CMDT.TXT
del CMDT.TXT
echo a && echo b
exit /b 7
