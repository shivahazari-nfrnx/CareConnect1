"""Black-box security probes against a running CareConnect hub dashboard (local test instance)."""
import http.client
import json
import sys
import time

HOST, PORT = "127.0.0.1", int(sys.argv[1]) if len(sys.argv) > 1 else 18080
USER, PW = "nurse", "Probe-Pass-2026"
results = []


def req(method, path, body=None, cookie=None, src="127.0.0.1", headers=None):
    c = http.client.HTTPConnection(HOST, PORT, timeout=10, source_address=(src, 0))
    h = dict(headers or {})
    if body is not None:
        h["Content-Type"] = "application/x-www-form-urlencoded"
    if cookie:
        h["Cookie"] = cookie
    c.request(method, path, body=body, headers=h)
    r = c.getresponse()
    data = r.read()
    out = (r.status, dict(r.getheaders()), data)
    c.close()
    return out


def rec(pid, name, expect, got, ok):
    results.append({"id": pid, "test": name, "expected": expect, "result": got, "pass": bool(ok)})
    print(("PASS " if ok else "FAIL ") + pid, name, "|", got)


def login(pw=PW, user=USER, src="127.0.0.1"):
    return req("POST", "/login", f"username={user}&password={pw}", src=src)


# D1-D3: nothing without a login
s, h, _ = req("GET", "/")
rec("D1", "Dashboard page without login", "redirect to /login", f"{s} -> {h.get('Location')}", s == 303 and h.get("Location") == "/login")
bad = []
for p in ("/api/state", "/api/me", "/events"):
    s, _, _ = req("GET", p)
    bad += [] if s == 401 else [f"{p}={s}"]
rec("D2", "Read APIs and live event stream without login", "401 on /api/state, /api/me, /events", "all 401" if not bad else ", ".join(bad), not bad)
bad = []
for p in ("/api/requests/1/handle", "/api/buttons/2005/remove"):
    s, _, _ = req("POST", p, "")
    bad += [] if s == 401 else [f"{p}={s}"]
rec("D3", "Mark handled / remove button without login", "401", "all 401" if not bad else ", ".join(bad), not bad)

# D4: wrong password and unknown user look the same
t0 = time.time(); s1, h1, _ = login("wrong-password"); t1 = time.time() - t0
t0 = time.time(); s2, h2, _ = login("wrong-password", user="nobody"); t2 = time.time() - t0
same = h1.get("Location") == h2.get("Location") == "/login?e=bad"
rec("D4", "Wrong password vs unknown user (no user-name leak)", "same reply, similar time",
    f"both {h1.get('Location')}; {t1*1000:.0f} ms vs {t2*1000:.0f} ms", same and abs(t1 - t2) < 0.15)

# D5: correct login and cookie flags
s, h, _ = login()
ck = h.get("Set-Cookie", "")
token = ck.split(";", 1)[0]
flags_ok = "HttpOnly" in ck and "SameSite=Strict" in ck and "Max-Age=43200" in ck and len(token.split("=", 1)[1]) >= 40
rec("D5", "Correct login sets a strong session cookie", "HttpOnly, SameSite=Strict, 12 h, random token >= 256 bits",
    f"{s}; flags: {'HttpOnly ' if 'HttpOnly' in ck else ''}{'SameSite=Strict ' if 'SameSite=Strict' in ck else ''}{'Secure' if 'Secure' in ck else '(no Secure: HTTP only)'}; token {len(token.split('=',1)[1])} chars",
    s == 303 and flags_ok)

s, _, b = req("GET", "/api/me", cookie=token)
rec("D6", "Logged-in user can use the API", "200 with user name", f"{s} {b.decode()[:60]}", s == 200 and USER in b.decode())

# D7: guessed / altered session tokens
bad = []
for fake in ("cc_session=AAAA", "cc_session=" + "A" * 43, token[:-1] + ("A" if token[-1] != "A" else "B"), "cc_session="):
    s, _, _ = req("GET", "/api/state", cookie=fake)
    bad += [] if s == 401 else [s]
rec("D7", "Guessed or altered session cookie", "401", "all 401" if not bad else str(bad), not bad)

# D8: path traversal and secret files
bad = []
for p in ("/../careconnect_hub.py", "/static/../users.json", "/users.json", "/careconnect.db", "/%2e%2e/users.json",
          "/static/%2e%2e/%2e%2e/etc/passwd", "/login/../users.json"):
    s, _, body = req("GET", p, cookie=token)
    if s == 200 and (b"salt" in body or b"import" in body or b"root:" in body or b"SQLite" in body):
        bad.append(f"{p}={s}")
rec("D8", "Path traversal / reading users.json, the database or source", "never served", "nothing leaked" if not bad else ", ".join(bad), not bad)

# D9: oversized login body is capped
s, h, _ = req("POST", "/login", "username=nurse&password=" + "x" * 200000)
rec("D9", "200 kB login body", "rejected without crashing", f"{s} -> {h.get('Location')}", s == 303)
s, _, _ = req("GET", "/api/me", cookie=token)
rec("D10", "Hub still serving after malformed input", "200", str(s), s == 200)

# D11: logout kills the session on the server
s, h, _ = req("POST", "/logout", "", cookie=token)
s2, _, _ = req("GET", "/api/state", cookie=token)
rec("D11", "Logout ends the session server-side", "old cookie refused afterwards", f"logout {s}; old cookie then {s2}", s2 == 401)

# D12: security headers (informational)
s, h, _ = login()
token = h.get("Set-Cookie", "").split(";", 1)[0]
s, h, _ = req("GET", "/", cookie=token)
present = [k for k in ("Content-Security-Policy", "X-Frame-Options", "X-Content-Type-Options", "Strict-Transport-Security") if k in h]
rec("D12", "Browser security headers", "CSP, X-Frame-Options, X-Content-Type-Options",
    ("present: " + ", ".join(present)) if present else f"none (Cache-Control: {h.get('Cache-Control')})", len(present) >= 3)

# D13: brute force lock-out, from a separate test address so it does not lock the others
src = "127.0.0.2"
for i in range(5):
    login("guess-%d" % i, src=src)
s, h, _ = login(src=src)                     # the RIGHT password, 6th try
locked = h.get("Location") == "/login?e=locked"
s3, h3, _ = login(src="127.0.0.3")           # another address is not affected
rec("D13", "Password guessing: 5 wrong tries, then the right one", "address locked for 5 min; others unaffected",
    f"6th try -> {h.get('Location')}; other address -> {h3.get('Location')}", locked and h3.get("Location") == "/")

# D14: transport
rec("D14", "Encrypted connection (HTTPS)", "TLS", "plain HTTP on port %d" % PORT, False)

json.dump(results, open(sys.argv[2] if len(sys.argv) > 2 else "dashboard_results.json", "w"), indent=1)
print(sum(r["pass"] for r in results), "of", len(results), "passed")
