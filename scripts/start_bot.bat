@echo off
rem Starts QuantBot from the project root so config.json, logs/ and the
rem KILL_SWITCH file all resolve to the right place. Point Task Scheduler
rem at this file to auto-start the bot at logon.
cd /d "%~dp0.."
build\quantbot.exe
