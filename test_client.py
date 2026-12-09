"""Quick test: connect to the mod, print state, jump randomly, restart on death."""
import json
import random
import socket

s = socket.create_connection(("127.0.0.1", 5555))
f = s.makefile("rw", newline="\n")

while True:
    line = f.readline()
    if not line:
        break
    state = json.loads(line)

    print(
        f"{state['percent']:6.2f}%  x={state['x']:8.1f}  y={state['y']:7.1f}  "
        f"ground={state['on_ground']}  can_jump={state['can_jump']}  "
        f"mode={state['mode']}  next_obs={state['obs'][:1]}"
    )

    if state["dead"] or state["complete"]:
        f.write("R\n")
    else:
        f.write("1\n" if random.random() < 0.05 else "0\n")
    f.flush()
