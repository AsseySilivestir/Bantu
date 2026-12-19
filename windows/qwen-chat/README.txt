Qwen Chat (Bantu)
=================

A small chat program that runs the Qwen2.5-0.5B-Instruct language model entirely
on your own PC. It is written in the Bantu language; nothing is sent to any server
after the one-time model download.

Start it from the Start menu ("Qwen Chat") or by double-clicking Qwen-Chat.bat.

CHOOSING A MODEL
DIRECT PATH: drag a .gguf file onto Qwen-Chat.bat (in the install folder), or run
  Qwen-Chat.bat "D:\models\qwen2.5-7b-instruct-q4_k_m.gguf"
and it loads that model without asking.

Otherwise the program asks "Model path>". Type or paste the path of a .gguf file, or drag the file
into the window. It remembers your choice; next time just press Enter. It works with any
model of the Qwen2 family (Qwen2, Qwen2.5, Qwen2.5-Coder ... from 0.5B up to 72B) in the
common GGUF formats (Q4_0, Q4_1, Q5_0, Q5_1, Q8_0, Q4_K, Q6_K, F16, F32).
Llama, Mistral, Gemma and Phi models are NOT supported yet; the program tells you if you
pick one.

A model that does not fit in memory is read from disk a block at a time ("streaming"). That
works for any size but is slow: a 7B model reads about 4 GB for every word. A fast SSD and
more CPU cores help. Set BTEXT_MEMORY_MB (default 3072) to change when this kicks in.

In the chat:   /load <path>  switch model     /model  show it     /mode auto|resident|stream
               /reset  forgets the conversation     /exit  quits

"Qwen Chat (low memory)" always keeps the model on disk and reads it block by block, using
about 35 MB of RAM whatever the model size. It is slower per word.

The model (about 400 MB) was downloaded to the "models" folder during installation.
If that failed, run download-model.bat when you are online.

Model: Qwen/Qwen2.5-0.5B-Instruct (Alibaba Cloud, Apache-2.0 licence), 4-bit GGUF.
This is a very small model: it is quick and private, but it makes mistakes, so
check anything important.
