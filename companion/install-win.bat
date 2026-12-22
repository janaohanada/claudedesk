@echo off
rem ClaudeDesk - instalador para Windows
rem Descarrega o companion para %USERPROFILE%\claudedesk\ e cria um atalho na pasta
rem de arranque (Startup) para que arranque sozinho, escondido, com o Windows.
rem Desinstalar: apaga %USERPROFILE%\claudedesk e o atalho ClaudeDesk em shell:startup
rem Uso sem pausa no fim (ex: pelo Claude Code):  install-win.bat nopause
setlocal
title ClaudeDesk - instalar
set "TV=__CLAUDEDESK_IP__"
if "%TV:~0,2%"=="__" set "TV=claudedesk.local"
set "CD_DIR=%USERPROFILE%\claudedesk"
set "CD_SCRIPT=%CD_DIR%\claudedesk_companion.py"
set "CD_LOG=%CD_DIR%\companion.log"

echo.
echo   ClaudeDesk - instalar no Windows
echo   --------------------------------
if not exist "%CD_DIR%" mkdir "%CD_DIR%"

rem ---- 1. Python 3
call :findpy
if defined PYEXE goto havepy
echo   Falta o Python 3.
where winget >nul 2>nul
if errorlevel 1 goto nopy
echo   A instalar o Python com o winget (pode demorar 1-2 minutos)...
winget install -e --id Python.Python.3.12 --scope user --silent --accept-package-agreements --accept-source-agreements
call :findpy
if defined PYEXE goto havepy
:nopy
echo.
echo   [erro] Instala o Python 3 em https://www.python.org/downloads/
echo          (marca "Add python.exe to PATH") e volta a correr este instalador.
start "" https://www.python.org/downloads/
goto end

:havepy
echo   [ok] Python: %PYEXE%

rem ---- 2. Descarregar o companion
where curl.exe >nul 2>nul
if errorlevel 1 (
  powershell -NoProfile -Command "Invoke-WebRequest -UseBasicParsing -Uri ('http://' + $env:TV + '/companion.py') -OutFile ($env:CD_SCRIPT + '.tmp')"
) else (
  curl.exe -fsSL "http://%TV%/companion.py" -o "%CD_SCRIPT%.tmp"
)
if not exist "%CD_SCRIPT%.tmp" (
  echo   [erro] Nao consegui falar com o ClaudeDesk em %TV%. Esta ligado e no mesmo Wi-Fi?
  goto end
)
move /y "%CD_SCRIPT%.tmp" "%CD_SCRIPT%" >nul
echo   [ok] Companion em %CD_SCRIPT%

rem ---- 3. Teste rapido
"%PYEXE%" "%CD_SCRIPT%" --dry-run --once >nul 2>nul
if errorlevel 1 (
  echo   [aviso] Ainda nao ha dados do Claude Code neste PC. Assim que o usares, o ClaudeDesk acorda.
) else (
  echo   [ok] Encontrei os dados do Claude Code
)

rem ---- 4. Atalho no arranque do Windows (pythonw = sem janela)
set "CD_PYW="
set "PYTMP=%CD_DIR%\pywpath.txt"
"%PYEXE%" -c "import sys,os;e=sys.executable;d,b=os.path.split(e);w=os.path.join(d,b.lower().replace('python','pythonw',1));a=os.path.join(os.environ.get('LOCALAPPDATA',''),'Microsoft','WindowsApps','pythonw.exe');w=a if 'windowsapps' in e.lower() and os.path.lexists(a) else w;print(w if os.path.lexists(w) else e)" > "%PYTMP%" 2>nul
set /p CD_PYW=<"%PYTMP%"
del "%PYTMP%" >nul 2>nul
if not defined CD_PYW set "CD_PYW=%PYEXE%"
powershell -NoProfile -Command "Get-CimInstance Win32_Process | Where-Object { $_.Name -like 'python*' -and $_.CommandLine -like '*claudedesk_companion*' } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }" >nul 2>nul
powershell -NoProfile -Command "$s = (New-Object -ComObject WScript.Shell).CreateShortcut([Environment]::GetFolderPath('Startup') + '\ClaudeDesk.lnk'); $s.TargetPath = $env:CD_PYW; $s.Arguments = [char]34 + $env:CD_SCRIPT + [char]34 + ' --log ' + [char]34 + $env:CD_LOG + [char]34; $s.WorkingDirectory = $env:CD_DIR; $s.Description = 'ClaudeDesk companion'; $s.Save()"
if errorlevel 1 (
  echo   [aviso] Nao consegui criar o atalho de arranque automatico.
) else (
  echo   [ok] Arranque automatico: atalho ClaudeDesk na pasta Startup
)
start "" "%CD_PYW%" "%CD_SCRIPT%" --log "%CD_LOG%"

echo.
echo   Pronto! Daqui a uns segundos o ClaudeDesk passa de OFFLINE para LIVE.
echo   Se a Firewall do Windows perguntar, carrega em Permitir.
echo   Registo: %CD_LOG%

:end
echo.
if /i not "%~1"=="nopause" pause
endlocal
exit /b 0

rem ---- devolve em PYEXE o caminho completo de um python.exe 3.8+
:findpy
set "PYEXE="
set "PYTMP=%CD_DIR%\pypath.txt"
if exist "%PYTMP%" del "%PYTMP%"
set "PYCODE=import sys; sys.exit(1) if sys.version_info < (3, 8) else print(sys.executable)"
where py >nul 2>nul && py -3 -c "%PYCODE%" > "%PYTMP%" 2>nul
if not exist "%PYTMP%" goto trypython
for %%A in ("%PYTMP%") do if %%~zA GTR 0 goto readpy
:trypython
python -c "%PYCODE%" > "%PYTMP%" 2>nul
for %%A in ("%PYTMP%") do if %%~zA GTR 0 goto readpy
for /d %%D in ("%LOCALAPPDATA%\Programs\Python\Python3*") do if exist "%%D\python.exe" "%%D\python.exe" -c "%PYCODE%" > "%PYTMP%" 2>nul
for %%A in ("%PYTMP%") do if %%~zA GTR 0 goto readpy
goto :eof
:readpy
set /p PYEXE=<"%PYTMP%"
del "%PYTMP%" >nul 2>nul
if not exist "%PYEXE%" set "PYEXE="
goto :eof
