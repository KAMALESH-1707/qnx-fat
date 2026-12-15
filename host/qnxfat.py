#!/usr/bin/env python3
"""qnxfat - host-side driver for QNX-FAT (stdlib only).

  qnxfat.py doctor                 check the QNX SDP, qcc, QEMU image tools
  qnxfat.py build [--variant V]    cross-compile all target programs (make)
  qnxfat.py image build|run|ip     wrap mkqnximage (QEMU x86_64 image)
  qnxfat.py deploy                 copy binaries/configs/scripts to the guest
  qnxfat.py run good|bad|tight     run a scenario on the guest, fetch results, build report
  qnxfat.py report [dir]           rebuild report.html from a results directory
  qnxfat.py live                   live mimic (fatctl watch) over ssh
  qnxfat.py demo                   good -> bad -> tight, then print the report paths
  qnxfat.py sim                    Linux emulation harness end-to-end (test without QNX)

Target selection: --host, $QNXFAT_HOST, else `mkqnximage --getip`, else 127.0.0.1.
SSH: --user (default root), --port ($QNXFAT_PORT). $QNXFAT_PASS + sshpass is used if present;
otherwise ssh asks (or use keys). Everything verified-by-running is on the guest; this
script only orchestrates.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
IMG_DIR = os.path.join(ROOT, "image")           # mkqnximage workspace
RESULTS = os.path.join(ROOT, "results")
GUEST_DIR = "/tmp/fat"
SSH_OPTS = ["-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=8"]


def sh(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.run(cmd, **kw)


def have(tool):
    return shutil.which(tool) is not None


def out(cmd, **kw):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)
        return r.returncode, (r.stdout + r.stderr).strip()
    except Exception as exc:                       # noqa: BLE001
        return 1, str(exc)


# ---------------------------------------------------------------- target access
def resolve_target(args):
    host = args.host or os.environ.get("QNXFAT_HOST")
    port = str(args.port or os.environ.get("QNXFAT_PORT") or "22")
    if not host and have("mkqnximage") and os.path.isdir(IMG_DIR):
        rc, o = out(["mkqnximage", "--getip"], cwd=IMG_DIR)
        last = o.splitlines()[-1].strip() if o else ""
        if rc == 0 and last.count(".") == 3:
            host = last
    if not host:
        host, port = "127.0.0.1", os.environ.get("QNXFAT_PORT", "2222")
    return host, port


def _ssh_prefix():
    pw = os.environ.get("QNXFAT_PASS")
    return ["sshpass", "-p", pw] if pw and have("sshpass") else []


def ssh(args, remote_cmd, tty=False):
    host, port = resolve_target(args)
    cmd = _ssh_prefix() + ["ssh"] + SSH_OPTS + ["-p", port] + (["-t"] if tty else []) \
        + ["%s@%s" % (args.user, host), remote_cmd]
    return sh(cmd)


def scp(args, srcs, dst, to_guest=True):
    """Copy files. Tries modern scp first, then legacy protocol (-O) for older sshd."""
    host, port = resolve_target(args)
    remote = lambda p: "%s@%s:%s" % (args.user, host, p)       # noqa: E731
    for legacy in ([], ["-O"]):
        cmd = _ssh_prefix() + ["scp"] + legacy + SSH_OPTS + ["-P", port]
        cmd += (list(srcs) + [remote(dst)]) if to_guest else ([remote(s) for s in srcs] + [dst])
        if sh(cmd).returncode == 0:
            return 0
    return 1


def fetch_dir(args, remote_dir, local_dir):
    """List remote_dir over ssh, then fetch each file (no tar/rsync needed on the guest)."""
    host, port = resolve_target(args)
    cmd = _ssh_prefix() + ["ssh"] + SSH_OPTS + ["-p", port, "%s@%s" % (args.user, host), "ls -1 %s" % remote_dir]
    r = subprocess.run(cmd, capture_output=True, text=True)
    names = [n.strip() for n in r.stdout.splitlines() if n.strip()]
    if r.returncode != 0 or not names:
        print("nothing to fetch from %s: %s" % (remote_dir, r.stderr.strip()))
        return 1
    return scp(args, ["%s/%s" % (remote_dir, n) for n in names], local_dir + "/", to_guest=False)


# ---------------------------------------------------------------- commands
def cmd_doctor(args):
    ok = True
    env = os.environ.get("QNX_TARGET") or os.environ.get("QNX_HOST")
    print("QNX_TARGET/QNX_HOST:", env or "NOT SET  -> run: source ~/qnx800/qnxsdp-env.sh")
    ok &= bool(env)
    for tool, hint in (("qcc", "SDP not sourced"), ("make", "sudo apt install make"),
                       ("mkqnximage", "SDP not sourced"), ("traceprinter", "SDP not sourced"),
                       ("qemu-system-x86_64", "sudo apt install qemu-system-x86"),
                       ("ssh", "sudo apt install openssh-client"), ("scp", "openssh-client")):
        p = shutil.which(tool)
        print("%-20s %s" % (tool, p or "MISSING (%s)" % hint))
        if not p and tool in ("qcc", "make", "mkqnximage", "ssh", "scp"):
            ok = False
    for opt in ("sshpass",):
        print("%-20s %s" % (opt, shutil.which(opt) or "optional (password automation)"))
    print("%-20s %s" % ("/dev/kvm", "present (fast QEMU)" if os.path.exists("/dev/kvm")
                                     else "absent -> QEMU runs without KVM (slow). WSL2: enable nested virtualization"))
    if have("qcc"):
        rc, o = out(["qcc", "-V"])
        variants = [ln.strip() for ln in o.splitlines() if "gcc_ntox86_64" in ln]
        print("qcc variants:", variants[:2] or "gcc_ntox86_64 not listed (check SDP install)")
    print("RESULT:", "ready" if ok else "fix the items above")
    return 0 if ok else 1


def cmd_build(args):
    if not have("qcc"):
        print("qcc not found: source ~/qnx800/qnxsdp-env.sh")
        return 1
    return sh(["make", "-C", ROOT, "VARIANT=" + args.variant]).returncode


def cmd_image(args):
    if not have("mkqnximage"):
        print("mkqnximage not found: source ~/qnx800/qnxsdp-env.sh")
        return 1
    os.makedirs(IMG_DIR, exist_ok=True)
    base = ["mkqnximage", "--type=qemu", "--arch=x86_64", "--hostname=fat"]
    if args.action == "build":
        extra = ["--ssh-ident=" + args.ssh_key] if args.ssh_key else []
        return sh(base + extra + ["--build"], cwd=IMG_DIR).returncode
    if args.action == "run":
        return sh(base + ["--run"], cwd=IMG_DIR).returncode
    return sh(["mkqnximage", "--getip"], cwd=IMG_DIR).returncode


def cmd_deploy(args):
    bdir = os.environ.get("QNXFAT_BUILD_DIR") or os.path.join(ROOT, "build")
    binaries = [os.path.join(bdir, b) for b in
                ("fatio", "fatctl", "logicd", "fatrun", "loadgen", "supervisor")]
    missing = [b for b in binaries if not os.path.exists(b)]
    if missing:
        print("not built yet:", ", ".join(os.path.basename(m) for m in missing), "-> run: qnxfat.py build")
        return 1
    files = binaries + [os.path.join(ROOT, "config", f) for f in ("logic.rules", "matrix.csv", "matrix_tight.csv")] \
        + [os.path.join(ROOT, "scripts", "run_scenario.sh")]
    if ssh(args, "mkdir -p %s" % GUEST_DIR).returncode != 0:
        print("cannot reach the guest over ssh (is the image running? see: image ip)")
        return 1
    if scp(args, files, GUEST_DIR + "/") != 0:
        return 1
    return ssh(args, "chmod +x %s/* ; ls -l %s" % (GUEST_DIR, GUEST_DIR)).returncode


def cmd_run(args):
    dest = os.path.join(RESULTS, args.scenario)
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    env = os.environ.get("QNXFAT_REMOTE_ENV", "")          # extra env for the guest script
    rc = ssh(args, "%s FAT_DIR=%s sh %s/run_scenario.sh %s" % (env, GUEST_DIR, GUEST_DIR, args.scenario)).returncode
    if fetch_dir(args, GUEST_DIR + "/out", dest) != 0:
        print("could not fetch results from the guest")
        return 1
    return _report(dest, rc)


def _report(directory, rc=None):
    import report
    if not os.path.exists(os.path.join(directory, "results.json")):
        print("no results.json in", directory)
        return 1
    path = report.make_report(directory)
    print("report:", path)
    return rc if rc is not None else 0


def cmd_report(args):
    return _report(args.dir)


def cmd_live(args):
    return ssh(args, "%s/fatctl watch" % GUEST_DIR, tty=True).returncode


def cmd_sim(args):
    """Build + run the Linux emulation harness end-to-end (no QNX needed; NOT a QNX run)."""
    rc = sh(["make", "-C", ROOT, "sim-test"]).returncode
    print("reports:", os.path.join(ROOT, "results-sim", "*", "report.html"))
    return rc


def cmd_demo(args):
    codes = {}
    for sc in ("good", "bad", "tight"):
        args.scenario = sc
        print("\n######## scenario: %s ########" % sc)
        codes[sc] = cmd_run(args)
    print("\nsummary (exit code per scenario; 0 = PASS):", codes)
    for sc in codes:
        print("  ", os.path.join(RESULTS, sc, "report.html"))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host")
    p.add_argument("--port")
    p.add_argument("--user", default="root")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("doctor").set_defaults(fn=cmd_doctor)
    b = sub.add_parser("build")
    b.add_argument("--variant", default="gcc_ntox86_64")
    b.set_defaults(fn=cmd_build)
    i = sub.add_parser("image")
    i.add_argument("action", choices=["build", "run", "ip"])
    i.add_argument("--ssh-key", help="public key to install in the image (mkqnximage --ssh-ident)")
    i.set_defaults(fn=cmd_image)
    sub.add_parser("deploy").set_defaults(fn=cmd_deploy)
    r = sub.add_parser("run")
    r.add_argument("scenario", choices=["good", "bad", "tight"])
    r.set_defaults(fn=cmd_run)
    rp = sub.add_parser("report")
    rp.add_argument("dir", nargs="?", default=os.path.join(RESULTS, "bad"))
    rp.set_defaults(fn=cmd_report)
    sub.add_parser("live").set_defaults(fn=cmd_live)
    sub.add_parser("demo").set_defaults(fn=cmd_demo)
    sub.add_parser("sim").set_defaults(fn=cmd_sim)
    args = p.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
