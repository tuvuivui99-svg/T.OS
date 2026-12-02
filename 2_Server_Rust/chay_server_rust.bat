@echo off
chcp 65001 >nul
setlocal
cd /d "%~dp0"

echo ==================================================
echo   T.OS - RUST VIDEO & AUDIO GATEWAY SERVER
echo   HTTP: 0.0.0.0:8765  |  UDP Discovery: 8764
echo ==================================================
echo.
echo Yeu cau trong PATH: yt-dlp va ffmpeg
echo Dang khoi dong rust_video_server.exe...
echo.

rust_video_server.exe
pause
