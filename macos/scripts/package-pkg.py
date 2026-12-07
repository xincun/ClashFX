#!/usr/bin/env python3
"""Package macos/dist/ClashFX.app into a non-relocatable signed/flat macOS ClashFX.pkg."""
from __future__ import annotations

import argparse
from html import escape
import os
from pathlib import Path
import plistlib
import re
import shlex
import subprocess
import tempfile
import xml.etree.ElementTree as ET

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_APP = REPO_ROOT / "macos/dist/ClashFX.app"
DEFAULT_PKG = REPO_ROOT / "macos/dist/ClashFX.pkg"
RULESET_GO = REPO_ROOT / "core-engine/internal/profile/ruleset.go"

PREINSTALL_PERL_FALLBACK = r'''use strict;
use warnings;
use Errno;
use JSON::PP qw(decode_json);
use Time::HiRes qw(sleep time);

sub read_file_bytes {
    my ($path) = @_;
    open my $fh, '<', $path or return undef;
    local $/;
    my $data = <$fh>;
    close $fh;
    return $data;
}

sub parse_json_file {
    my ($path) = @_;
    my $raw = read_file_bytes($path);
    return undef unless defined $raw;
    $raw =~ s/^\xEF\xBB\xBF//;
    my $obj = eval { decode_json($raw) };
    return (ref($obj) eq 'HASH') ? $obj : undef;
}

my $enabled = 0;
my %seen_cfg;
my @cfg_dirs;
my $add_cfg_dir = sub {
    my ($d) = @_;
    return unless defined $d;
    $d =~ s/^\s+|\s+$//g;
    return if $d eq '' || $seen_cfg{$d}++;
    push @cfg_dirs, $d;
};

my $explicit_data_dir = $ENV{CLASHFX_AI_LOCK_TEST_DATA_DIR} // '';
my $svc_data_dir = $ENV{CLASHFX_AI_LOCK_TEST_SVC_DATA_DIR} // '';
if ($svc_data_dir eq '' && $explicit_data_dir eq '') {
    $svc_data_dir = '/Library/Application Support/ClashFX';
}

if ($svc_data_dir ne '') {
    my $guard = parse_json_file("$svc_data_dir/ai-guard-state.json");
    if ($guard && $guard->{enabled}) {
        $enabled = 1;
        $add_cfg_dir->($guard->{config_dir});
    }
}

my %seen_app;
my @app_dirs;
my $add_app_dir = sub {
    my ($d) = @_;
    return unless defined $d && $d ne '';
    return if $seen_app{$d}++;
    push @app_dirs, $d;
};

if ($explicit_data_dir ne '') {
    $add_app_dir->($explicit_data_dir);
} else {
    if (defined $ENV{HOME} && $ENV{HOME} ne '') {
        $add_app_dir->("$ENV{HOME}/.config/clashfx");
    }
    if (opendir my $dh, '/Users') {
        while (my $ent = readdir $dh) {
            next if $ent =~ /^\./ || lc($ent) eq 'shared';
            my $p = "/Users/$ent/.config/clashfx";
            $add_app_dir->($p) if -d $p;
        }
        closedir $dh;
    }
}

for my $app_dir (@app_dirs) {
    my $st = parse_json_file("$app_dir/settings.json");
    next unless $st && $st->{claudeProxyLockEnabled};
    $enabled = 1;
    my $custom = $st->{custom_config_dir} // '';
    $custom =~ s/^\s+|\s+$//g;
    $add_cfg_dir->($custom ne '' ? $custom : $app_dir);
}

exit 0 unless $enabled;

my (@exact_names, @exact_paths, @name_res, @path_res);
my %seen_rule;

sub wildcard_to_re {
    my ($pat) = @_;
    my $out = '(?i)^';
    for my $ch (split //, $pat) {
        if ($ch eq '*') { $out .= '.*'; }
        elsif ($ch eq '?') { $out .= '.'; }
        else { $out .= quotemeta($ch); }
    }
    $out .= '$';
    return eval { qr{$out} };
}

my $add_rule = sub {
    my ($tp, $payload) = @_;
    return unless defined $tp && defined $payload;
    $tp = uc($tp);
    $tp =~ s/^\s+|\s+$//g;
    $payload =~ s/^\s+|\s+$//g;
    return if $tp eq '' || $payload eq '';
    return if $seen_rule{"$tp,$payload"}++;
    if ($tp eq 'PROCESS-NAME') {
        push @exact_names, lc($payload);
    } elsif ($tp eq 'PROCESS-PATH') {
        push @exact_paths, lc($payload);
    } elsif ($tp eq 'PROCESS-NAME-REGEX') {
        my $re = eval { qr{$payload} };
        push @name_res, $re if $re;
    } elsif ($tp eq 'PROCESS-PATH-REGEX') {
        my $re = eval { qr{$payload} };
        push @path_res, $re if $re;
    } elsif ($tp eq 'PROCESS-NAME-WILDCARD') {
        my $re = wildcard_to_re($payload);
        push @name_res, $re if $re;
    } elsif ($tp eq 'PROCESS-PATH-WILDCARD') {
        my $re = wildcard_to_re($payload);
        push @path_res, $re if $re;
    }
};

$add_rule->('PROCESS-NAME-REGEX', $ENV{CLASHFX_AI_NAME_RE});
$add_rule->('PROCESS-PATH-REGEX', $ENV{CLASHFX_AI_PATH_RE});

for my $dir (@cfg_dirs) {
    for my $sub ('clashfx-rulesets', 'ruleset') {
        my $raw = read_file_bytes("$dir/$sub/clashfx-ai-lock.list");
        next unless defined $raw;
        for my $line (split /\r?\n/, $raw) {
            $line =~ s/^\s+|\s+$//g;
            next if $line eq '' || $line =~ /^#/;
            my ($tp, $rest) = split /,/, $line, 2;
            next unless defined $rest;
            $add_rule->($tp, $rest);
        }
        last;
    }
}

my %own = map { $_ => 1 } (
    'clashfx', 'clashfx.exe',
    'clashfx-ui', 'clashfx-ui.exe',
    'clashfx-daemon', 'clashfx-daemon.exe',
    'clashfx-service', 'clashfx-service.exe',
    'mihomo_core', 'mihomo_core.exe',
);

my $self_pid = $$;
my $parent_pid = getppid();

sub find_matching_pids {
    open my $ps, '-|', '/bin/ps', '-axo', 'pid=,comm=' or return ();
    my @pids;
    my %seen_pid;
    while (my $line = <$ps>) {
        $line =~ s/^\s+|\s+$//g;
        next unless $line =~ /^(\d+)\s+(.+)$/;
        my ($pid, $exe) = (int($1), $2);
        next if $pid <= 1 || $pid == $self_pid || $pid == $parent_pid || $seen_pid{$pid};
        (my $name = $exe) =~ s{^.*/}{};
        next if $own{lc($name)};

        my $matched = 0;
        my $lc_name = lc($name);
        my $lc_exe = lc($exe);
        for my $w (@exact_names) { if ($lc_name eq $w) { $matched = 1; last; } }
        if (!$matched) {
            for my $w (@exact_paths) { if ($lc_exe eq $w) { $matched = 1; last; } }
        }
        if (!$matched && $name ne '') {
            for my $re (@name_res) { if ($name =~ $re) { $matched = 1; last; } }
        }
        if (!$matched && $exe ne '') {
            for my $re (@path_res) { if ($exe =~ $re) { $matched = 1; last; } }
        }
        if ($matched) {
            $seen_pid{$pid} = 1;
            push @pids, $pid;
        }
    }
    close $ps;
    return @pids;
}

sub is_alive {
    my ($pid) = @_;
    return 0 if $pid <= 0;
    return 1 if kill(0, $pid);
    return $!{EPERM} ? 1 : 0;
}

sub terminate_pids {
    my (@pids) = @_;
    return unless @pids;
    kill('TERM', $_) for @pids;
    my $deadline = time() + 1.2;
    while (time() < $deadline) {
        my $alive = 0;
        for my $pid (@pids) {
            if (is_alive($pid)) { $alive = 1; last; }
        }
        last unless $alive;
        sleep(0.08);
    }
    for my $pid (@pids) {
        kill('KILL', $pid) if is_alive($pid);
    }
    my $kill_deadline = time() + 0.2;
    while (time() < $kill_deadline) {
        my $alive = 0;
        for my $pid (@pids) {
            if (is_alive($pid)) { $alive = 1; last; }
        }
        last unless $alive;
        sleep(0.04);
    }
}

my @first = find_matching_pids();
if (@first) {
    terminate_pids(@first);
    sleep(0.12);
    my @second = find_matching_pids();
    terminate_pids(@second) if @second;
}
exit 0;
'''

PREINSTALL_SH_TEMPLATE = """#!/bin/bash
set -u

MARKER="/var/run/clashfx-gui-was-running"
rm -f "$MARKER"

CONSOLE_USER=$(stat -f '%Su' /dev/console 2>/dev/null || true)
CONSOLE_UID=$(id -u "$CONSOLE_USER" 2>/dev/null || true)

# If AI Proxy Lock is enabled, terminate protected AI clients BEFORE quitting
# ClashFX / disarming pf AI Guard / stopping TUN to prevent direct IP leaks.
kill_ai_clients_if_locked() {
    local svc_bin=""
    if [ -x "/Applications/ClashFX.app/Contents/MacOS/clashfx-service" ]; then
        svc_bin="/Applications/ClashFX.app/Contents/MacOS/clashfx-service"
    elif [ -x "/Library/Application Support/ClashFX/bin/clashfx-service" ]; then
        svc_bin="/Library/Application Support/ClashFX/bin/clashfx-service"
    fi
    if [ -z "${CLASHFX_AI_LOCK_FORCE_FALLBACK:-}" ] && [ -n "$svc_bin" ]; then
        if "$svc_bin" kill-ai-clients --if-ai-lock-enabled >/dev/null 2>&1; then
            return 0
        fi
    fi
    if [ -x "/usr/bin/perl" ]; then
        CLASHFX_AI_NAME_RE=__AI_NAME_RE__ \\
        CLASHFX_AI_PATH_RE=__AI_PATH_RE__ \\
        /usr/bin/perl -e '__PERL_FALLBACK__' >/dev/null 2>&1 || true
    fi
}
kill_ai_clients_if_locked

if pgrep -f '/Applications/ClashFX.app/Contents/MacOS/ClashFX' >/dev/null 2>&1; then
    touch "$MARKER"
    chmod 600 "$MARKER"
    if [ -n "$CONSOLE_USER" ] && [ "$CONSOLE_USER" != "root" ] && [ -n "$CONSOLE_UID" ]; then
        launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" "/Applications/ClashFX.app/Contents/MacOS/ClashFX" --quit >/dev/null 2>&1 || true
    fi
    for _ in $(seq 1 15); do
        if ! pgrep -f '/Applications/ClashFX.app/Contents/MacOS/ClashFX' >/dev/null 2>&1; then
            break
        fi
        sleep 0.2
    done
    # Allow clashfx-daemon a brief grace window to complete quit_daemon teardown.
    for _ in $(seq 1 10); do
        if ! pgrep -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1; then
            break
        fi
        sleep 0.2
    done
fi

if pgrep -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1; then
    pkill -TERM -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1 || true
    for _ in $(seq 1 10); do
        if ! pgrep -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1; then
            break
        fi
        sleep 0.2
    done
    if pgrep -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1; then
        pkill -KILL -f '/Applications/ClashFX.app/Contents/MacOS/(ClashFX|clashfx-daemon)' >/dev/null 2>&1 || true
        sleep 0.2
    fi
fi

exit 0
"""

POSTINSTALL_SH = """#!/bin/bash
set -eu

APP_PATH="/Applications/ClashFX.app"
MARKER="/var/run/clashfx-gui-was-running"

/usr/bin/xattr -cr "$APP_PATH" 2>/dev/null || true
/usr/sbin/chown -R root:wheel "$APP_PATH"
/bin/chmod -R a+rX "$APP_PATH"

# Re-check AI Lock right before restarting the privileged LaunchDaemon so any AI app
# opened during payload extraction is stopped before launchctl bootout/bootstrap.
"$APP_PATH/Contents/MacOS/clashfx-service" kill-ai-clients --if-ai-lock-enabled >/dev/null 2>&1 || true

"$APP_PATH/Contents/MacOS/clashfx-service" install --source-dir "$APP_PATH/Contents/MacOS"

WAS_RUNNING=0
if [ -f "$MARKER" ]; then
    WAS_RUNNING=1
fi
rm -f "$MARKER"

if [ "$WAS_RUNNING" = "1" ] || [ -z "${COMMAND_LINE_INSTALL:-}" ]; then
    CONSOLE_USER=$(stat -f '%Su' /dev/console 2>/dev/null || true)
    CONSOLE_UID=$(id -u "$CONSOLE_USER" 2>/dev/null || true)
    if [ -n "$CONSOLE_USER" ] && [ "$CONSOLE_USER" != "root" ] && [ -n "$CONSOLE_UID" ]; then
        launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" open -a "$APP_PATH" >/dev/null 2>&1 || true
    fi
fi

exit 0
"""


def load_ailock_patterns() -> tuple[str, str]:
    text = RULESET_GO.read_text(encoding="utf-8")
    m_name = re.search(r"AILockProcessNamePattern\s*=\s*`([^`]+)`", text)
    m_path = re.search(r"AILockDarwinPathPattern\s*=\s*`([^`]+)`", text)
    if not m_name or not m_path:
        raise RuntimeError(f"Failed to extract AILock patterns from {RULESET_GO}")
    return m_name.group(1), m_path.group(1)


def render_preinstall_script() -> str:
    name_pat, path_pat = load_ailock_patterns()
    escaped_perl = PREINSTALL_PERL_FALLBACK.replace("'", "'\"'\"'")
    return (
        PREINSTALL_SH_TEMPLATE.replace("__AI_NAME_RE__", shlex.quote(name_pat))
        .replace("__AI_PATH_RE__", shlex.quote(path_pat))
        .replace("__PERL_FALLBACK__", escaped_perl)
    )


def read_app_version(app_path: Path) -> str:
    info_plist = app_path / "Contents/Info.plist"
    with info_plist.open("rb") as f:
        info = plistlib.load(f)
    ver = str(info.get("CFBundleShortVersionString") or "").strip()
    if not ver:
        raise SystemExit(f"Missing CFBundleShortVersionString in {info_plist}")
    return ver


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, default=DEFAULT_APP)
    parser.add_argument("--out", type=Path, default=DEFAULT_PKG)
    parser.add_argument("--version", default="")
    args = parser.parse_args()

    if not args.app.exists():
        raise SystemExit(f"App bundle not found: {args.app}")
    version = args.version.strip() or read_app_version(args.app)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    if args.out.exists():
        args.out.unlink()

    with tempfile.TemporaryDirectory(prefix="clashfx-pkg-") as tmp_str:
        tmp = Path(tmp_str)
        payload_root = tmp / "root"
        app_dst = payload_root / "Applications/ClashFX.app"
        app_dst.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["ditto", str(args.app), str(app_dst)], check=True, timeout=60)

        comp_plist = tmp / "component.plist"
        subprocess.run(
            ["pkgbuild", "--analyze", "--root", str(payload_root), str(comp_plist)],
            check=True,
            timeout=60,
        )
        with comp_plist.open("rb") as f:
            components = plistlib.load(f)
        if not components:
            raise RuntimeError("pkgbuild --analyze produced no bundle components")
        for comp in components:
            comp["BundleIsRelocatable"] = False
            comp["BundleHasStrictIdentifier"] = True
            comp["BundleIsVersionChecked"] = False
            comp["BundleOverwriteAction"] = "upgrade"
        with comp_plist.open("wb") as f:
            plistlib.dump(components, f)

        scripts_dir = tmp / "scripts"
        scripts_dir.mkdir(parents=True, exist_ok=True)
        preinstall_path = scripts_dir / "preinstall"
        postinstall_path = scripts_dir / "postinstall"
        preinstall_path.write_text(render_preinstall_script(), encoding="utf-8")
        postinstall_path.write_text(POSTINSTALL_SH, encoding="utf-8")
        preinstall_path.chmod(0o755)
        postinstall_path.chmod(0o755)

        subprocess.run(["bash", "-n", str(preinstall_path)], check=True)
        subprocess.run(["bash", "-n", str(postinstall_path)], check=True)
        perl_check_path = tmp / "preinstall-fallback.pl"
        perl_check_path.write_text(PREINSTALL_PERL_FALLBACK, encoding="utf-8")
        subprocess.run(["/usr/bin/perl", "-c", str(perl_check_path)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)

        comp_pkg = tmp / "ClashFX-component.pkg"
        subprocess.run(
            [
                "pkgbuild",
                "--root",
                str(payload_root),
                "--component-plist",
                str(comp_plist),
                "--scripts",
                str(scripts_dir),
                "--identifier",
                "com.clashfx.pkg.app",
                "--version",
                version,
                "--install-location",
                "/",
                str(comp_pkg),
            ],
            check=True,
            timeout=180,
        )

        dist_xml = tmp / "Distribution.xml"
        dist_xml.write_text(
            f"""<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>ClashFX</title>
    <options customize="never" require-scripts="true" hostArchitectures="x86_64,arm64"/>
    <domains enable_anywhere="false" enable_currentUserHome="false" enable_localSystem="true"/>
    <volume-check>
        <allowed-os-versions>
            <os-version min="12.0"/>
        </allowed-os-versions>
    </volume-check>
    <choices-outline>
        <line choice="com.clashfx.pkg.choice"/>
    </choices-outline>
    <choice id="com.clashfx.pkg.choice" visible="false">
        <pkg-ref id="com.clashfx.pkg.app"/>
    </choice>
    <pkg-ref id="com.clashfx.pkg.app" version="{escape(version, quote=True)}" onConclusion="none">ClashFX-component.pkg</pkg-ref>
</installer-gui-script>
""",
            encoding="utf-8",
        )

        subprocess.run(
            [
                "productbuild",
                "--distribution",
                str(dist_xml),
                "--package-path",
                str(tmp),
                str(args.out),
            ],
            check=True,
            timeout=180,
        )

        expanded = tmp / "expanded"
        subprocess.run(
            ["pkgutil", "--expand-full", str(args.out), str(expanded)],
            check=True,
            timeout=120,
        )
        comp_expanded = expanded / "ClashFX-component.pkg"
        pkg_info = comp_expanded / "PackageInfo"
        if not pkg_info.is_file():
            raise RuntimeError(f"Missing PackageInfo in expanded pkg: {pkg_info}")
        pkg_info_text = pkg_info.read_text(encoding="utf-8", errors="replace")
        pkg_xml = ET.fromstring(pkg_info_text)
        if pkg_xml.attrib.get("relocatable") != "false":
            raise RuntimeError(f"Expected pkg-info relocatable='false', got {pkg_xml.attrib!r}:\n{pkg_info_text}")
        for reloc in pkg_xml.findall(".//relocate"):
            if len(list(reloc)) > 0:
                raise RuntimeError(f"Expected non-relocatable <relocate/> with zero bundle entries:\n{pkg_info_text}")

        for script_name in ("preinstall", "postinstall"):
            script_file = comp_expanded / "Scripts" / script_name
            if not script_file.is_file() or not os.access(script_file, os.X_OK):
                raise RuntimeError(f"Missing or non-executable script in pkg: {script_file}")

        payload_bin = comp_expanded / "Payload/Applications/ClashFX.app/Contents/MacOS/ClashFX"
        if not payload_bin.is_file():
            raise RuntimeError(f"Missing ClashFX binary in pkg payload: {payload_bin}")

    print(f"[OK] Packaged & verified non-relocatable PKG (v{version}) -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
