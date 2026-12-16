@echo off
rem Same chat, but the model stays on disk and is read block by block (about 35 MB of RAM).
rem Slower per word, useful on PCs with very little free memory.
set "BTEXT_MODE=stream"
call "%~dp0Qwen-Chat.bat"
