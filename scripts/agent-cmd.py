#!/usr/bin/env python3
"""Send an authenticated command to the resident PS4 Cast agent (TCP 9192).

  scripts/agent-cmd.py launch     # open PS4 Cast as the signed-in user
  scripts/agent-cmd.py stop       # stop the agent (to bootstrap a newer one)

Uses the HMAC protocol in payloads/ps4cast-dpi/agent_proto.h and the secret the
deploy script stored in .ps4cast-agent-secret when it bootstrapped the agent.
"""
import importlib.util, os, socket, struct, subprocess, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location("dpi", os.path.join(ROOT, "scripts", "push-goldhen-dpi.py"))
dpi = importlib.util.module_from_spec(spec); spec.loader.exec_module(dpi)
CMDS = {"stop": 0, "launch": 2}

def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] not in CMDS:
        print(__doc__.strip(), file=sys.stderr); return 2
    secret = dpi.load_secret()
    if not secret:
        print("no .ps4cast-agent-secret: bootstrap the agent with scripts/redeploy.sh first", file=sys.stderr); return 2
    ps4 = os.environ.get("PS4_IP") or subprocess.run([os.path.join(ROOT, "scripts", "find-ps4.sh")],
                                                    capture_output=True, text=True).stdout.strip()
    with socket.create_connection((ps4, 9192), timeout=10) as s:
        s.settimeout(30)
        hello = b""
        while len(hello) < 5 + 32:
            chunk = s.recv(64)
            if not chunk: raise SystemExit("agent closed before greeting")
            hello += chunk
        if hello[:5] != b"PCAG1": raise SystemExit("not the PS4 Cast agent")
        s.sendall(dpi.agent_request(secret, hello[5:37], struct.pack("<I", CMDS[sys.argv[1]])))
        line = b""
        while not line.endswith(b"\n"):
            chunk = s.recv(256)
            if not chunk: break
            line += chunk
    out = line.decode(errors="replace").strip()
    print(out or "(no reply)")
    return 0 if out.startswith(("READY", "BYE")) else 1

if __name__ == "__main__":
    sys.exit(main())
