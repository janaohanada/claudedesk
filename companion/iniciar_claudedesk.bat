@echo off
title ClaudeDesk companion
cd /d "%~dp0"
where py >nul 2>nul && (py -3 claudedesk_companion.py %*) || (python claudedesk_companion.py %*)
pause
