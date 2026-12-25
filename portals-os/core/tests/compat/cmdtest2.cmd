@echo off
rem what npm's and pip's .cmd files, venv's activate.bat and build scripts use of cmd.exe
rem every line prints NAME=[value]; test.sh compares them
SETLOCAL
set "A=one two"
echo t1=[%A%]
echo t2=[%A:~4%] [%A:~0,3%] [%A:~-3%] [%A:~1,-2%] [%A:two=2%] [%A:* =rest %]
echo t3=[%~n0] [%~x0] [%~nx1] [%1] [%~1]
FOR /F "delims=" %%F IN ('CALL "%COMSPEC%" /c echo from "a command"') DO (
  SET "OUT=%%F"
)
echo t4=[%OUT%]
IF EXIST "%~f0" (
  SET "_prog=yes"
) ELSE (
  SET "_prog=no"
  SET PATHEXT=%PATHEXT:;.JS;=;%
)
echo t5=[%_prog%]
for /f "tokens=1,3* delims=:," %%a in ("k1:v1:k2,v2:rest,of it") do echo t6=[%%a] [%%b] [%%c]
setlocal enabledelayedexpansion
set N=0
for %%i in (a b c) do (
  set /a N+=1
  set "L=!L!%%i!N!"
)
echo t7=[!L!] [%N%]
endlocal
echo t8=[%L%]
call :sub "q r" s
echo t9=[%SUBRES%] rc=%ERRORLEVEL%
if "%A%"=="one two" if /i ONE==one echo t10=[nested if]
if 9 lss 10 (if 10 gtr 9 echo t11=[numbers]) else echo t11=[wrong]
(echo b1 & (echo b2)) | (echo t12 & more_missing 2>nul || echo t12b)
set /a X=(2+3)*4-7%%4, Y=1^<^<4
echo t13=[%X%] [%Y%]
rem the trick of npm's shims: goto a label that is not there ends the file's context, and the rest of the line still runs
call :shim a "b c"
echo t14 rc=%ERRORLEVEL%
for /l %%i in (3,-1,1) do <nul set /p "=%%i,"
echo.
echo t16=[%~dp0]| find_nothing 2>nul || echo t16=[pipe failed]
if not defined NOPE echo t17=[undefined %NOPE%]
echo t18="a & b | c > d" ^& ^| ^>
for %%x in (%~nx0) do echo t19=[%%~nx] [%%~xx]
cmd /d /s /c "echo t20=["quoted"]"
cmd /c "echo t21 && exit 3" || echo t21b

echo t22 & if 1==2 (echo no) else (echo t23)
if 1==2 (
  echo no
) else if 1==1 (
  echo t24
) else (
  echo no
)
call :where
exit /b 9
:where
echo t25=[%0] [%~nx0]
exit /b 0
:sub
setlocal
set "R=%~1"
endlocal & set "SUBRES=%R%-%2"
exit /b 4
:shim
endLocal & goto #_undefined_# 2>NUL || title %COMSPEC% & cmd /c "exit 6" %*
