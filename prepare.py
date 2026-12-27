#!/usr/bin/python3 -I
"""Prepare and test this Galaxy Book's speaker driver in DKMS's build tree."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

CODEC = "codecs/realtek/snd-hda-codec-alc269"
BUNDLED = {  # Ubuntu 7.0.0-48.48, unmodified modules
    CODEC: "BEBB13D8D4A8F98D1C83608",
    "codecs/realtek/snd-hda-codec-realtek-lib": "883DCA80A2C181522496EB5",
    "codecs/snd-hda-codec-generic": "7941704FC8084CB7CC25C7D",
    "common/snd-hda-codec": "7B5B2B720999C474DB4C666",
    "codecs/side-codecs/snd-hda-scodec-component": "B9806E358B3A06CE6F1B610",
}


def require(ok, text):
    if not ok:
        raise RuntimeError(text)


def output(*args):
    return sp.check_output(args, text=True).strip()


def module(base, name, saved):
    for suffix in (".ko.zst", ".ko", ".ko.xz", ".ko.gz"):
        stock = base / (name + suffix)
        if stock.is_file():
            return stock
        # DKMS moves an overridden in-tree module to original_module.
        old = saved / stock.name
        origin = saved / (stock.name + ".origin")
        if old.is_file() and origin.is_file() and Path(origin.read_text().strip()).resolve() == stock.resolve():
            return old
    raise RuntimeError(f"No original module for {name}")


def digest(file, algo="sha256"):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, algo).hexdigest()


def sources(kernel, stock, base):
    """Use only the exact, authenticated Ubuntu build that shipped this codec."""
    import apt
    deb = "linux-modules-" + kernel
    fmt = "-f=${source:Package} ${source:Version}"
    source, version = output("dpkg-query", "-W", fmt, deb).split()
    require(output("dpkg-query", "-W", fmt, "linux-headers-" + kernel) == f"{source} {version}",
            "Headers and modules are from different source packages")
    sums = Path(f"/var/lib/dpkg/info/{deb}.md5sums").read_text().splitlines()
    path = (base / (str(Path(CODEC).parent) + "/" + stock.name)).resolve()
    require(f"{digest(stock, 'md5')}  {str(path).lstrip('/')}" in sums, "Modified distribution module")
    series = kernel.split("-")[0]
    require(source in ("linux", "linux-hwe-" + series.rsplit(".", 1)[0]), "Not an Ubuntu generic kernel")
    name = source + "-source-" + series
    index = apt.Cache()
    pkg = index[name].versions[version]
    require(pkg.source_name == source and pkg.source_version == version and pkg.sha256 and
            any(o.trusted and o.origin == "Ubuntu" and o.component == "main" for o in pkg.origins),
            "No matching trusted Ubuntu source package")
    print(f"gb4-audio: extracting HDA files from {name}={version}", flush=True)
    with tempfile.TemporaryDirectory(prefix="gb4-") as tmp:
        tmp = Path(tmp)
        local = Path("/var/cache/apt/archives") / Path(pkg.filename).name
        if not local.is_file():
            with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="gb4-apt-") as download:
                if os.geteuid() == 0:
                    shutil.chown(download, user="_apt")
                sp.run(["apt-get", "-o", "Acquire::Retries=1", "-o", "Acquire::http::Timeout=15",
                        "-o", "APT::Get::AllowUnauthenticated=false", "download", f"{name}={version}"],
                       cwd=download, check=True, timeout=180)
                [fresh] = Path(download).glob("*.deb")
                local = tmp / "source.deb"
                require(not fresh.is_symlink() and fresh.is_file(), "Unexpected download")
                shutil.copyfile(fresh, local)
        require(digest(local) == pkg.sha256, "Ubuntu source SHA256 mismatch")
        sp.run(["dpkg-deb", "-x", local, tmp], check=True)
        [archive] = (tmp / "usr/src").glob("linux*-source-*.tar.bz2")
        # No downloaded build scripts or Makefiles. Extract only the required
        # codec source and private HDA headers. Fail if any of them moved.
        files = sorted(p for p in Path("hda").rglob("*") if p.suffix in (".c", ".h"))
        prefix = archive.name.removesuffix(".tar.bz2") + "/sound/"
        sp.run(["tar", "-xjf", archive, "-C", tmp, "--no-same-owner",
                *(prefix + str(f) for f in files)], check=True)
        for f in files:
            shutil.copyfile(tmp / prefix / f, f)


def prepare(kernel, saved):
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+-[0-9]+-generic", kernel), "Unexpected kernel")
    require(Path("/sys/class/dmi/id/product_name").read_text().strip() == "940XGK", "Wrong machine")
    require(Path("make.log").is_file() and Path.cwd().name == "build", "Run via DKMS only")
    kdir = Path("/lib/modules") / kernel / "build"
    base = kdir.parent / "kernel/sound/hda"
    originals = {m: module(base, m, saved) for m in BUNDLED}
    stock = originals[CODEC]
    require(output("modinfo", "-F", "vermagic", stock).split()[0] == kernel, "Wrong kernel module")
    marker = Path("/var/lib/gb4-audio") / ("retry-" + kernel)
    if os.geteuid() == 0:
        marker.unlink(missing_ok=True)
    if kernel.startswith("7.0.0-") and all(output("modinfo", "-F", "srcversion", f) == BUNDLED[m]
                                          for m, f in originals.items()):
        print("gb4-audio: using bundled Ubuntu 7.0.0-48.48 HDA sources", flush=True)
    else:
        try:
            sources(kernel, stock, base)
        except (KeyError, sp.CalledProcessError, sp.TimeoutExpired) as e:
            # Offline updates may not have network access. Only retry
            # unavailable sources, never incompatible patches or builds.
            if os.geteuid() == 0 and (isinstance(e, KeyError) or e.cmd[0] == "apt-get"):
                marker.parent.mkdir(exist_ok=True)
                marker.touch()
            raise
    path = Path("hda/codecs/realtek/alc269.c")
    require(not re.search(r"0xca07\b|MAX98390", path.read_text(), re.I), "Review new upstream amp support")
    sp.run(["patch", "--batch", "--forward", "--fuzz=0", "-p0", "-i", "gb4.patch"], check=True)
    # Build here so incompatibility can return DKMS skip status 77 without
    # breaking Ubuntu upgrades. DKMS handles all signing and installation.
    sp.run(["make", "-j4", f"KDIR={kdir}"], check=True)
    patched = Path("hda") / (CODEC + ".ko")
    require(output("modinfo", "-F", "vermagic", stock) == output("modinfo", "-F", "vermagic", patched),
            "Module version mismatch")
    def symbols(f):
        return set(output("modprobe", "--show-modversions", f).splitlines())
    old, new = symbols(stock), symbols(patched)
    require(old and old <= new and {s.split()[-1] for s in new - old} <=
            {"snd_hda_codec_setup_stream", "__snd_hda_codec_cleanup_stream"},
            "Unexpected change in imported kernel symbols or CRCs")
    print(f"gb4-audio: checked {len(old)} original symbol versions for {kernel}, {len(new-old)} added")


if __name__ == "__main__":
    try:
        prepare(sys.argv[1], Path(sys.argv[2]))
    except Exception as error:
        print(f"gb4-audio: skipping build, keeping Ubuntu modules: {error}", file=sys.stderr)
        sys.exit(77)
