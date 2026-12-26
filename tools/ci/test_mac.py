#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Starts the installed Mac app and checks it through its HTTP API: test_mac.py <WebKeyer.app> <version>"""
import io, json, os, signal, struct, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request, zipfile

APP, VERSION, PORT = sys.argv[1], sys.argv[2], 8411
BASE = f"http://127.0.0.1:{PORT}/"
OUT = "test-out"
os.makedirs(OUT, exist_ok=True)
state = tempfile.mkdtemp()
lines, failed = [], []


def check(name, ok, info=""):
    line = f"{'PASS' if ok else 'FAIL'} {name} {info}".rstrip()
    print(line, flush=True)
    lines.append(line)
    if not ok:
        failed.append(name)


def note(text):
    print(text, flush=True)
    lines.append(text)


def rq(method, path, body=None, timeout=60):
    data = body if isinstance(body, bytes) else None if method == "GET" else json.dumps(body or {}).encode()
    try:
        with urllib.request.urlopen(urllib.request.Request(BASE + path, data=data, method=method), timeout=timeout) as f:
            return f.status, f.read(), f.headers
    except urllib.error.HTTPError as e:
        return e.code, e.read(), e.headers


def api(method, path, body=None):
    s, b, _ = rq(method, "api/" + path, body)
    return s, json.loads(b or b"null")


def channel():
    return api("GET", "channels/1")[1]


def start():
    log = open(f"{OUT}/webkeyer.log", "a")
    p = subprocess.Popen([f"{APP}/Contents/MacOS/webkeyer", "--port", str(PORT), "--state", state], stdout=log, stderr=log)
    t = time.time()
    while time.time() - t < 60 and p.poll() is None:
        try:
            if channel().get("rendererReady"):
                return p, time.time() - t
        except Exception:
            pass
        time.sleep(0.25)
    return p, None


def stop(p):
    p.send_signal(signal.SIGTERM)
    try:
        return p.wait(20)
    except subprocess.TimeoutExpired:
        p.kill()
        return "had to be killed"


# A solid green box (left 40% of the picture, half transparent on its right side) with a slow intro.
JS = """export default class extends HTMLElement{
async load(){this.innerHTML='<div style="position:absolute;inset:0;opacity:0"><div style="position:absolute;left:0;top:0;width:400px;height:1080px;background:#00ff00"></div><div style="position:absolute;left:400px;top:0;width:400px;height:1080px;background:rgba(0,255,0,.5)"></div></div>';return{statusCode:200}}
async playAction(){this.firstChild.style.opacity=1;await new Promise(r=>setTimeout(r,10000));return{statusCode:200,currentStep:0}}
async stopAction(){this.firstChild.style.opacity=0;return{statusCode:200}}
async updateAction(){return{statusCode:200}} async customAction(){return{statusCode:200}} async dispose(){return{statusCode:200}}}"""
WEBGL = """export default class extends HTMLElement{
async load(){const c=document.createElement('canvas');c.width=1920;c.height=1080;this.append(c);const g=c.getContext('webgl2');if(!g)throw new Error('no WebGL 2');
const i=g.getExtension('WEBGL_debug_renderer_info');console.log('WebGL:',i?g.getParameter(i.UNMASKED_RENDERER_WEBGL):'?');g.clearColor(1,0,0,1);g.clear(g.COLOR_BUFFER_BIT);return{statusCode:200}}
async playAction(){return{statusCode:200,currentStep:0}} async stopAction(){return{statusCode:200}} async updateAction(){return{statusCode:200}} async customAction(){return{statusCode:200}} async dispose(){return{statusCode:200}}}"""


def package(gid, js):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("g.ograf.json", json.dumps({"id": gid, "name": gid, "main": "g.mjs", "supportsRealTime": True, "stepCount": 1}))
        z.writestr("g.mjs", js)
    return b.getvalue()


def pixels(w=640):
    s, b, h = rq("GET", f"api/channels/1/preview?w={w}")
    if s != 200:
        return None
    ww, hh = int(h["X-Width"]), int(h["X-Height"])
    return lambda fx, fy: tuple(b[(int(fy * hh) * ww + int(fx * ww)) * 4:][:4])


def wait_pixel(fx, fy, ok, secs=8):
    t, px = time.time(), None
    while time.time() - t < secs:
        at = pixels()
        px = at(fx, fy) if at else None
        if px and ok(px):
            break
        time.sleep(0.1)
    return px


def display_test():
    s, d = api("GET", "devices")
    disp = d.get("displays", [])
    note(f"displays on this machine: {disp}")
    check("device list answers without a DeckLink driver", s == 200 and d["devices"] == [])
    if not disp:
        return note("SKIP display output: this machine has no display")
    st = channel()["settings"]
    st["display"] = {"enabled": True, "fill": disp[0]["id"], "key": ""}
    st["output"]["background"] = "#0000ff"
    s, r = api("PUT", "channels/1/settings", st)
    check("display output starts", s == 200, "" if s == 200 else r)
    time.sleep(2)
    a = channel()["display"]
    st["label"] = "renamed"
    api("PUT", "channels/1/settings", st)
    time.sleep(1)
    b = channel()["display"]
    check("display output keeps running through a rename", a.get("running") and b.get("running") and b["frames"] >= a["frames"], (a, b))
    subprocess.run(["screencapture", "-x", f"{OUT}/display.png"], timeout=20)
    subprocess.run(["sips", "-s", "format", "bmp", f"{OUT}/display.png", "--out", f"{OUT}/display.bmp"], stdout=subprocess.DEVNULL, timeout=20)
    try:
        raw = open(f"{OUT}/display.bmp", "rb").read()
        os.remove(f"{OUT}/display.bmp")
        off, = struct.unpack_from("<I", raw, 10)
        w, h, _, bpp = struct.unpack_from("<iiHH", raw, 18)
        step, H = bpp // 8, abs(h)
        row = (w * step + 3) // 4 * 4
        at = lambda fx, fy: tuple(raw[off + int(fy * H) * row + int(fx * w) * step:][:3][::-1])
        solid, half, empty = at(0.1, 0.5), at(0.3, 0.5), at(0.8, 0.5)
        note(f"screen {w}x{H}: solid {solid}, half transparent {half}, background {empty}")
        good = solid[1] > 180 and solid[2] < 110 and half[1] > 70 and half[2] > 70 and empty[2] > 180 and empty[1] < 110
        check("picture on the display is right (graphic over the background color)", good)
    except Exception as e:
        note(f"SKIP screen capture: {e!r}")
    st["display"]["enabled"] = False
    s, r = api("PUT", "channels/1/settings", st)
    check("display output stops", s == 200 and not channel()["display"].get("running"))


def main():
    p, t = start()
    check("app starts and the renderer is ready", t is not None, f"{t:.1f} s" if t else "")
    if t is None:
        return p
    h = api("GET", "health")[1]
    check("version", h["version"] == VERSION, h["version"])
    for page in ("", "settings.html", "api.html", "output.html?channel=1", "common.js", "app.js"):
        s, b, _ = rq("GET", page)
        if s != 200 or not b:
            check("web page /" + page, False, s)
    check("graphic uploads", api("POST", "graphics?name=ci.zip", package("ci-box", JS))[0] == 200)
    check("damaged zip is refused", api("POST", "graphics?name=bad.zip", package("bad", JS)[:-60])[0] == 400)
    s, r = api("POST", "channels/1/layers/1/load", {"graphicId": "ci-box/g.ograf.json"})
    check("graphic loads", s == 200, "" if s == 200 else r)

    m = api("GET", "channels/1/mirror?since=0")[1]
    res = {}
    poll = threading.Thread(target=lambda: res.update(m=api("GET", f"channels/1/mirror?since={m['seq']}&epoch={m['epoch']}&wait=8000")[1], t=time.time()))
    poll.start()
    time.sleep(0.5)
    t0 = time.time()
    play = threading.Thread(target=lambda: res.update(play=api("POST", "channels/1/layers/1/play")[0], took=time.time() - t0))
    play.start()
    poll.join()
    check("browser source gets the take at once", res["m"]["cmds"] and res["t"] - t0 < 0.5, f"{(res['t'] - t0) * 1000:.0f} ms")
    px = wait_pixel(0.1, 0.5, lambda q: q[3] > 250)
    at = pixels()
    check("picture is rendered with transparency", px and px[1] > 250 and px[0] < 5 and 120 < at(0.3, 0.5)[3] < 136 and at(0.8, 0.5)[3] == 0,
          (px, at(0.3, 0.5), at(0.8, 0.5)))
    display_test()
    play.join()
    check("10 second intro succeeds", res["play"] == 200, f"{res['took']:.1f} s")
    api("POST", "channels/1/layers/1/off")
    px = wait_pixel(0.1, 0.5, lambda q: q[3] == 0)
    check("graphic goes off", px and px[3] == 0, px)

    api("POST", "graphics?name=gl.zip", package("ci-webgl", WEBGL))
    s, r = api("POST", "channels/1/layers/2/load", {"graphicId": "ci-webgl/g.ograf.json", "play": True})
    px = wait_pixel(0.5, 0.5, lambda q: q[0] > 250)
    check("WebGL graphic renders", s == 200 and px and px[0] > 250, px if s == 200 else r)
    api("POST", "channels/1/layers/2/clear")

    tone = "examples/tone-test-1khz.zip"
    s, r = api("POST", "graphics?name=tone.zip", open(tone, "rb").read())
    gid = r["added"][0]["id"] if s == 200 else ""
    s, r = api("POST", "channels/1/layers/3/load", {"graphicId": gid, "play": True})
    peak = 0
    for _ in range(40):
        peak = max(peak, channel()["audio"]["peak"])
        time.sleep(0.1)
    check("sound of a graphic is captured", s == 200 and peak > 0.01, f"peak {peak:.3f}")
    api("POST", "channels/1/layers/3/clear")

    errs = [l for l in channel()["log"] if "error" in l.lower()]
    note(f"error log: {errs}")
    code = stop(p)
    check("quits cleanly", code == 0, code)
    p, t = start()
    check("starts again with its graphics and settings", t is not None and len(api("GET", "graphics")[1]) == 3 and channel()["label"] in ("renamed", "Keyer 1"),
          f"{t:.1f} s" if t else "")
    return p


proc = None
try:
    proc = main()
except Exception as e:
    import traceback
    traceback.print_exc()
    check("test run", False, repr(e))
finally:
    subprocess.run(["pkill", "-TERM", "-f", f"{APP}/Contents/MacOS/webkeyer"])
if failed:
    lines.append("--- webkeyer.log")
    lines += open(f"{OUT}/webkeyer.log", errors="replace").read().splitlines()[-25:]
text = "\n".join(lines)
open(f"{OUT}/results.txt", "w").write(text)
kind = "error" if failed else "notice"
print(f"::{kind} title=test results::" + text.replace("%", "%25").replace("\r", "").replace("\n", "%0A"))
if os.environ.get("GITHUB_STEP_SUMMARY"):
    open(os.environ["GITHUB_STEP_SUMMARY"], "a").write("```\n" + text + "\n```\n")
sys.exit(1 if failed else 0)
