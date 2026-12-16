Qwen Chat (Bantu)
=================

A small chat program that runs the Qwen2.5-0.5B-Instruct language model entirely
on your own PC. It is written in the Bantu language; nothing is sent to any server
after the one-time model download.

Start it from the Start menu ("Qwen Chat") or by double-clicking Qwen-Chat.bat.

In the chat:   /reset  forgets the conversation     /exit  quits

"Qwen Chat (low memory)" keeps the model on disk and reads it block by block, using
about 35 MB of RAM instead of ~400 MB. It is slower per word.

The model (about 400 MB) was downloaded to the "models" folder during installation.
If that failed, run download-model.bat when you are online.

Model: Qwen/Qwen2.5-0.5B-Instruct (Alibaba Cloud, Apache-2.0 licence), 4-bit GGUF.
This is a very small model: it is quick and private, but it makes mistakes, so
check anything important.
