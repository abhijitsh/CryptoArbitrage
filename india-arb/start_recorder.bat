@echo off
REM Launch the supervised recorder. Registered as a logon scheduled task so the
REM recording survives a reboot or a sleep/wake cycle, not just a crash.
REM
REM The supervisor already handles process death and venue outages; this handles
REM the machine itself. Between them, the only way recording stops is if someone
REM stops it deliberately.
REM
REM Manual use:  start_recorder.bat        (hourly files)
REM              start_recorder.bat 1800   (30-minute files)

set ROTATE=%1
if "%ROTATE%"=="" set ROTATE=3600

cd /d "%~dp0"
start "" /min C:\msys64\usr\bin\bash.exe -lc "cd '%~dp0' && exec bash supervise.sh %ROTATE%"
