#!/usr/bin/env python3
"""Wrap a third-party MPC instrument plugin in an MPE Stack: N copies of it on ONE plugin track.

    tools/make_stack.py "<plugin folder>" [--copies 4] [--bend 2] [--out DIR] [--name NAME]

<plugin folder> is an installed-format folder, "<Manufacturer> - VST - <Name>" with a plugin.json
(from a plugin's zip, or copied off the MPC). The result is a new folder, "MPE Tools - VST -
<Name> Stack", to copy into "VST2 Plugins"; the original is not changed. The new folder contains
a copy of the original plugin, so share it only if that plugin's licence allows it.

--bend is how many semitones the wrapped plugin bends at full pitch bend (its own bend range
setting, often 2 or 12). It is only the starting value; "Out Bend" on the stack's page changes it.

Akai's and AIR's built-in instruments cannot be wrapped: they are part of the MPC program.
See stack/README.md.
"""
import argparse, copy, json, os, re, shutil, subprocess, sys, tempfile, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDK = os.path.join(ROOT, "third_party", "mpc-plugin-builder-sdk")
VENDOR = "MPE Tools"
DESTS = ["Off", "Ch Press", "Poly AT", "CC1 Mod", "CC2", "CC11 Expr", "CC74"]
# The stack's own settings, in the order of enum Own in stack/MPEStack.cpp, with their choices.
OWN = [("Voices", []), ("In Bend", []), ("Out Bend", []), ("Master Ch", ["1", "16", "None"]), ("Y Dest", DESTS),
       ("Z Dest", DESTS), ("Y Depth", []), ("Z Depth", []), ("Z Start", ["Last", "Velocity", "Zero"]), ("Chs Seen", [])]
MAX_NAME = 31           # the VST2 effect name limit the stack reports with


def die(msg):
    sys.exit("make_stack: " + msg)


def sdk_module(name):
    sys.path.insert(0, os.path.join(SDK, "tools"))
    return __import__(name)


def compile_stack(build, target, out):
    """target: arm32, arm64 or native. Uses the SDK's compiler and its ARM targets."""
    flags = ["-std=c++17", "-O2", "-fPIC", "-shared", "-fvisibility=hidden", "-Wall",
             "-I" + os.path.join(SDK, "framework"), "-I" + os.path.join(ROOT, "shared"),
             os.path.join(ROOT, "stack", "MPEStack.cpp"), "-o", out, "-ldl"]
    if target == "native":
        argv = [os.environ.get("CXX", "c++")] + flags
    else:
        zig_target, cpu = build.ARM_TARGETS[target][:2]
        argv = build.find_zig() + ["c++", "-target", zig_target, "-mcpu=" + cpu, "-Wl,-s"] + flags
    r = subprocess.run(argv, capture_output=True, text=True)
    if r.returncode != 0:
        die("compiling for %s failed:\n%s" % (target, r.stderr))


def renamed(node, names, prefix):
    """The generated page brings its own component definitions; prefix them so they cannot
    replace the wrapped plugin's components of the same name."""
    if isinstance(node, dict):
        return {k: renamed(v, names, prefix) for k, v in node.items()}
    if isinstance(node, list):
        return [renamed(v, names, prefix) for v in node]
    return prefix + node if isinstance(node, str) and node in names else node


def add_page(skins, first, gen_ui, tmp):
    """Adds a "STACK" page with the stack's own settings to the plugin's own screens."""
    tui_path, q_path = os.path.join(skins, "TUI.json"), os.path.join(skins, "Q-Links.json")
    if not (os.path.isfile(tui_path) and os.path.isfile(q_path)):
        return "the plugin has no screens of its own, so the MPC's default page shows every setting"
    with open(tui_path, encoding="utf-8") as f: tui = json.load(f)
    with open(q_path, encoding="utf-8") as f: qlinks = json.load(f)
    tabs = tui["pageData"]["tabs"]
    if len(tabs) >= getattr(gen_ui, "MAX_PAGES", 32):
        return "the plugin already has the most pages the MPC allows; the stack's settings are reachable by automation only"

    # Let the SDK draw the page, from a description of a plugin that has only our settings.
    params = [{"index": first + i, "id": None, "name": n, "label": "", "display": "", "default": 0.0,
               "automatable": n != "Chs Seen", "kind": "choice" if c else "float", "choices": c}
              for i, (n, c) in enumerate(OWN)]
    filler = [{"index": i, "id": None, "name": "inner %d" % i, "label": "", "display": "", "default": 0.0,
               "automatable": True, "kind": "float", "choices": []} for i in range(first)]
    p_path, u_path, out = (os.path.join(tmp, n) for n in ("params.json", "ui.json", "page"))
    with open(p_path, "w") as f:
        json.dump({"name": "Stack", "vendor": VENDOR, "isInstrument": True, "params": filler + params}, f)
    with open(u_path, "w") as f:
        json.dump({"pages": [{"name": "STACK", "controls": [{"param": n, "widget": "knob"} for n, _ in OWN]}]}, f)
    r = subprocess.run([sys.executable, os.path.join(SDK, "tools", "gen_ui.py"), "--params", p_path, "--ui", u_path,
                        "--out", out, "--quiet"], capture_output=True, text=True)
    if r.returncode != 0:
        die("the SDK could not draw the settings page:\n" + r.stdout + r.stderr)
    with open(os.path.join(out, "TUI.json"), encoding="utf-8") as f: page = json.load(f)
    with open(os.path.join(out, "Q-Links.json"), encoding="utf-8") as f: page_q = json.load(f)

    defs = page["pageData"]["componentDefinitions"]["localComponentDefinitions"]
    names = {d["key"] for d in defs}
    pngs = [n for n in os.listdir(out) if n.endswith(".png")]
    page = renamed(renamed(page, names, "stack "), set(pngs), "stack_")
    for n in pngs:
        shutil.copyfile(os.path.join(out, n), os.path.join(skins, "stack_" + n))
    fn = 1 + max(t["fnKeyIndex"] for t in tabs)
    tab = copy.deepcopy(page["pageData"]["tabs"][0])
    tab["fnKeyIndex"], tab["fnKeySubIndex"] = fn, 0
    tabs.append(tab)
    cd = tui["pageData"].setdefault("componentDefinitions", {"version": 2, "importFiles": [], "localComponentDefinitions": []})
    cd.setdefault("localComponentDefinitions", []).extend(page["pageData"]["componentDefinitions"]["localComponentDefinitions"])
    row = copy.deepcopy(page_q["Screen Mode Q-Links"]["map"][0])
    row["Tab"], row["SubTab"] = fn + 1, 1
    qlinks["Screen Mode Q-Links"]["map"].append(row)
    with open(tui_path, "w", encoding="utf-8") as f: json.dump(tui, f)
    with open(q_path, "w", encoding="utf-8") as f: json.dump(qlinks, f)
    return None


def own_base(skins):
    """Where the stack's own parameters start: well past every parameter the plugin's screens
    use (a downloaded plugin cannot be asked how many it has). 0 = right after the plugin's
    own, for a plugin without screens: the MPC then lists every parameter, gaps included."""
    highest = -1
    for n in ("TUI.json", "Q-Links.json"):
        try:
            with open(os.path.join(skins, n), encoding="utf-8") as f: text = f.read()
        except OSError:
            return 0
        highest = max([highest] + [int(m) for m in re.findall(r'Parameter (\d+)', text)]
                      + [int(m) for m in re.findall(r'"Q-Link \d+": *(\d+)', text)])
    return (highest // 256 + 1) * 256 if highest % 256 < 192 else (highest // 256 + 2) * 256


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder")
    ap.add_argument("--copies", type=int, default=4, help="copies of the plugin, 1..16 = notes at once (default 4)")
    ap.add_argument("--bend", type=int, default=2, help="the plugin's own pitch bend range in semitones (default 2)")
    ap.add_argument("--out", default=os.path.join(ROOT, "stack", "build"), help="where to put the new folder")
    ap.add_argument("--name", help="name of the new plugin (default: \"<Name> Stack\")")
    ap.add_argument("--native", help="a build of the plugin for this computer, to test the stack in the SDK's simulator")
    a = ap.parse_args()
    if not 1 <= a.copies <= 16: die("--copies must be 1..16")
    if not 1 <= a.bend <= 96: die("--bend must be 1..96")
    if not os.path.isfile(os.path.join(SDK, "tools", "build.py")): die("run tools/setup_sdk.sh first")
    src = os.path.abspath(a.folder)
    try:
        with open(os.path.join(src, "plugin.json"), encoding="utf-8") as f: meta = json.load(f)
    except (OSError, ValueError) as e:
        die("%s is not a plugin folder with a readable plugin.json (%s)" % (src, e))
    if not meta.get("isInstrument", str(meta.get("kind", "instrument")).lower() == "instrument"):
        die("%s is an effect; only instruments receive MIDI" % meta.get("name"))
    if meta.get("supportsMPE"):
        print("note: %s says it supports MPE itself; one plain copy of it should already do per-note bends" % meta["name"])

    # A single "file" means one library; the MPC uses it only when neither 32 nor 64 is given.
    libs = {k: meta.get("file" + k[3:]) for k in ("arm32", "arm64")}
    if not any(libs.values()): die("plugin.json names no file32 or file64 library")
    for rel in filter(None, libs.values()):
        full = os.path.realpath(os.path.join(src, rel))
        if not full.startswith(os.path.realpath(src) + os.sep) or not os.path.isfile(full): die("library %s is missing" % rel)

    name = a.name or (meta["name"][:MAX_NAME - 6].rstrip() + " Stack")
    if len(name.encode()) > MAX_NAME: die("the name must be at most %d bytes" % MAX_NAME)
    folder = re.sub(r'["#@,;:<>*^|?\\/]', "", "%s - VST - %s" % (VENDOR, name))
    final = os.path.join(os.path.abspath(a.out), folder)
    dst = final + ".partial"             # so a run that fails never leaves a folder that looks finished
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns("Presets"))

    build, gen_ui = sdk_module("build"), sdk_module("gen_ui")
    os.makedirs(os.path.join(dst, "Stack"))
    # Stable for a given plugin and name, so saved projects find it again; printable, as uids are.
    crc = zlib.crc32(("%s|%s|%s" % (meta.get("manufacturer"), meta.get("uid"), name)).encode())
    uid = "M" + "".join("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"[(crc >> s) % 62] for s in (0, 8, 16))
    skins = os.path.join(dst, "Plugin Skins")
    base = own_base(skins)
    cfg = {"base": base, "name": name, "vendor": VENDOR, "uid": "0x" + uid.encode().hex(), "copies": a.copies, "outbend": a.bend}
    new = dict(meta, name=name, manufacturer=VENDOR, uid=uid, format="vst2", kind="instrument",
               description="%d copies of %s on one track, one MPE note each." % (a.copies, meta["name"]))
    # supportsMPE (the MPC's MPE badge) goes too: the SDK's validator allows it only for plugins that
    # answer Akai's MPE settings extension, which the stack does not.
    for k in ("supportsMPE", "file", "macOS-arm64", "macOS-intel64", "windows-intel64", "windows-arm64", "file32", "file64"): new.pop(k, None)
    for target, rel in libs.items():
        if not rel: continue
        out = "Stack/mpe-stack-%s.so" % target
        compile_stack(build, target, os.path.join(dst, out))
        new["file" + target[3:]] = out
        cfg["inner" + target[3:]] = "../" + rel

    with tempfile.TemporaryDirectory() as tmp:
        if a.native:
            test = os.path.join(os.path.abspath(a.out), folder + " (native test)")
            shutil.rmtree(test, ignore_errors=True); os.makedirs(test)
            shutil.copyfile(a.native, os.path.join(test, "inner.so"))
            compile_stack(build, "native", os.path.join(test, "mpe-stack.so"))
            with open(os.path.join(test, "stack.cfg"), "w") as f:
                f.write("".join("%s = %s\n" % kv for kv in dict(cfg, innernative="inner.so").items()))
            sim = os.path.join(tmp, "host_sim")
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-I" + os.path.join(SDK, "framework"),
                            os.path.join(SDK, "tools", "host-sim", "host_sim.cpp"), "-o", sim, "-ldl", "-lpthread"], check=True)
            r = subprocess.run([sim, os.path.join(test, "mpe-stack.so"), "test"], capture_output=True, text=True,
                               env=dict(os.environ, MPC_PLUGIN_FOLDER=dst))
            print("\n".join(l for l in r.stdout.splitlines() if l.startswith(("FAIL", "WARN", "Result"))))
            if r.returncode != 0: die("the simulator found a problem: do not put this on an MPC")
        problem = add_page(skins, base, gen_ui, tmp)

    with open(os.path.join(dst, "Stack", "stack.cfg"), "w") as f:
        f.write("# Written by tools/make_stack.py. Read by the library beside it.\n" + "".join("%s = %s\n" % kv for kv in cfg.items()))
    with open(os.path.join(dst, "plugin.json"), "w", encoding="utf-8") as f: json.dump(new, f, indent=2)
    shutil.rmtree(final, ignore_errors=True)
    os.rename(dst, final)
    print("%s\n  %d copies of %s, starting bend range +-%d" % (final, a.copies, meta["name"], a.bend))
    if os.path.isdir(os.path.join(src, "Presets")): print("  note: its preset files were left out (they name the original plugin)")
    if problem: print("  note: no settings page: " + problem)


if __name__ == "__main__":
    main()
