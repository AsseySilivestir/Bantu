@echo off
rem Same chat, but the model always stays on disk and is read block by block (tiny RAM use).
rem Slower per word; use it for models that are too big for your memory.
set "BTEXT_MODE=stream"
call "%~dp0Qwen-Chat.bat"
