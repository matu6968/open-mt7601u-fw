#!/usr/bin/env python3
"""Hardware qualification of MT7601U firmware against a wired OpenWrt test router.

Run as root. The adapter under test, the router (over Ethernet) and this host are
changed temporarily; `--restore` undoes everything, also after a crashed run.
"""
import argparse
import contextlib
import ctypes
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import select
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent.parent
QUAL = ROOT / 'build' / 'qual'
STATE_FILE = QUAL / 'state.json'
FIRMWARE = Path('/lib/firmware/updates/mt7601u.bin')
NM_CONF = Path('/run/NetworkManager/conf.d/90-mtqual.conf')
NM_PROFILE = 'mtqual-sta'
NS = 'mtqual'
RUN = Path('/run/mtqual')
USB_ID = ('148f', '7601')
ROUTER_BACKUP = '/root/qual-backup'
ROUTER_FILES = 'wireless network firewall dhcp'
AP_NET = '10.42.77'
IPERF_PORT = 5301
BCAST_PORT = 5399
GATE_MBPS = 3.75
USBDEVFS_RESET = 0x5514
MON_IOCT_RING_SIZE = 0x9204

IMAGES = {
    # What make builds; preflight refuses them if a source file is newer.
    'quiet': ROOT / 'target_firmware' / 'mt7601u.bin',
    'verbose': ROOT / 'target_firmware' / 'mt7601u-verbose.bin',
    'imilab': ROOT.parent.parent / 'blobs' / 'imilab-7601ufw.bin',
    # Built from 7c9191c, the commit before MCU power saving; for diagnosis only.
    'nopower': QUAL / 'bisect' / 'nopower-verbose.bin',
    # HEAD with MCU sleep during USB suspend disabled; for diagnosis only.
    'nosleep': QUAL / 'bisect' / 'nosleep-verbose.bin',
    # HEAD with candidate wake-up fixes for the suspend failure; for diagnosis only.
    'wakesrc': QUAL / 'bisect' / 'wakesrc-verbose.bin',
    'wakeboth': QUAL / 'bisect' / 'wakeboth-verbose.bin',
    # HEAD with parts of the USB-suspend sleep removed; for diagnosis only.
    'light': QUAL / 'bisect' / 'light-verbose.bin',
    'standbyonly': QUAL / 'bisect' / 'standbyonly-verbose.bin',
    'nostandby': QUAL / 'bisect' / 'nostandby-verbose.bin',
    # HEAD with light sleep that ends on a host request; candidate fix under test.
    'lightsetup': QUAL / 'bisect' / 'lightsetup-verbose.bin',
    # Mode 5 for USB suspend: the failing 6449248 verbose image, cb7f355 with mode 5 put
    # back, and the candidate fix; for diagnosis only.
    'deepold': QUAL / 'bisect' / 'deepold-verbose.bin',
    'deepsetup': QUAL / 'bisect' / 'deepsetup-verbose.bin',
    'deep': QUAL / 'bisect' / 'deep-verbose.bin',
    'deepquiet': QUAL / 'bisect' / 'deep-quiet.bin',
    # The same, also noticing a suspend while WLAN is disabled.
    'deep2': QUAL / 'bisect' / 'deep2-verbose.bin',
    'deep2quiet': QUAL / 'bisect' / 'deep2-quiet.bin',
    # The override installed before testing began; for diagnosis only.
    'everyday': QUAL / 'original-override.bin',
}
CANDIDATES = ['quiet', 'verbose', 'imilab']
REPO_KO = QUAL / 'linux-ap' / 'mt7601u.ko'


class Fail(Exception):
    """A test step did not meet its requirement."""


def log(message):
    print(f'[{time.strftime("%H:%M:%S")}] {message}', flush=True)


LAST_NOTIFICATION = []


def as_desktop_user(*cmd):
    """Run a command on the session bus of the user who ran sudo, or return None."""
    uid = os.environ.get('SUDO_UID') or str(os.getuid())
    gid = os.environ.get('SUDO_GID') or str(os.getgid())
    bus = Path(f'/run/user/{uid}/bus')
    if uid == '0' or not bus.exists() or not shutil.which(cmd[0]):
        return None
    full = ['env', f'DBUS_SESSION_BUS_ADDRESS=unix:path={bus}', *cmd]
    # Root cannot talk to the user's session bus: drop to that user.
    if os.geteuid() == 0:
        full = ['setpriv', f'--reuid={uid}', f'--regid={gid}', '--init-groups', *full]
    return run(full, check=False, timeout=10)


def notify(summary, body='', urgent=False, keep=False):
    """Desktop notification. Never stops the run.

    Urgent ones stay until dismiss_notification(). Others expire and, unless
    keep is set, are left out of the notification history.
    """
    cmd = ['notify-send', '--print-id', '--app-name=MT7601U tests',
           f'--urgency={"critical" if urgent else "normal"}']
    if not keep:
        cmd += ['--transient', '--expire-time=10000']
    if LAST_NOTIFICATION:
        cmd.append(f'--replace-id={LAST_NOTIFICATION[0]}')
    done = as_desktop_user(*cmd, summary, body)
    if done is None or done.returncode:
        return False
    if done.stdout.strip().isdigit():
        LAST_NOTIFICATION[:] = [done.stdout.strip()]
    return True


def dismiss_notification():
    """Remove a prompt that no longer applies. GNOME ignores expiry times."""
    if LAST_NOTIFICATION:
        as_desktop_user('gdbus', 'call', '--session', '--dest', 'org.freedesktop.Notifications',
                        '--object-path', '/org/freedesktop/Notifications', '--method',
                        'org.freedesktop.Notifications.CloseNotification', LAST_NOTIFICATION.pop())


def run(cmd, check=True, timeout=60, input_text=None):
    try:
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                              input=input_text)
    except subprocess.TimeoutExpired:
        if check:
            raise Fail(f'timeout after {timeout}s: {shlex.join(cmd)}')
        return subprocess.CompletedProcess(cmd, 124, '', 'timeout')
    if check and done.returncode:
        raise Fail(f'{shlex.join(cmd)} -> {done.returncode}: {done.stderr.strip()[-300:]}')
    return done


def ns(*cmd, **kwargs):
    return run(['ip', 'netns', 'exec', NS, *cmd], **kwargs)


def wait_for(what, predicate, timeout, interval=1.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = predicate()
        if value:
            return value
        time.sleep(interval)
    raise Fail(f'timed out after {timeout}s waiting for {what}')


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# ---------------------------------------------------------------- saved state

class State(dict):
    """What must be undone. Written to disk before each change."""

    def load(self):
        if STATE_FILE.exists():
            self.update(json.loads(STATE_FILE.read_text()))
        return self

    def save(self):
        QUAL.mkdir(parents=True, exist_ok=True)
        temporary = STATE_FILE.with_suffix('.tmp')
        temporary.write_text(json.dumps(self, indent=1))
        temporary.chmod(0o600)
        temporary.replace(STATE_FILE)


# ------------------------------------------------------------------- router

class Router:
    def __init__(self, address):
        self.address = address

    def sh(self, script, check=True, timeout=60):
        return run(['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5',
                    '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                    '-o', 'HostKeyAlgorithms=+ssh-rsa', '-o', 'LogLevel=ERROR',
                    f'root@{self.address}', script], check=check, timeout=timeout)

    def alive(self):
        return self.sh('true', check=False, timeout=15).returncode == 0

    def backup(self):
        self.sh(f'[ -f {ROUTER_BACKUP}/.done ] || {{ mkdir -p {ROUTER_BACKUP} && '
                f'for f in {ROUTER_FILES}; do cp /etc/config/$f {ROUTER_BACKUP}/ || exit 1; '
                f'done && touch {ROUTER_BACKUP}/.done; }}')

    def restore(self):
        self.sh(f'[ -f {ROUTER_BACKUP}/.done ] || exit 0; '
                f'for f in {ROUTER_FILES}; do cp {ROUTER_BACKUP}/$f /etc/config/$f || exit 1; '
                f'done; rm -rf {ROUTER_BACKUP}; (sleep 1; /etc/init.d/network restart; wifi) '
                '</dev/null >/dev/null 2>&1 &')

    def wait(self):
        if self.alive():
            return
        print('\a\n>>> Test router unreachable: check its power and the Ethernet cable.',
              flush=True)
        notify('Test router unreachable', 'Check its power and the Ethernet cable.', urgent=True)
        wait_for('the test router', self.alive, 3600, 5)
        dismiss_notification()

    def _wireless(self, channel, options):
        self.wait()
        script = [f'uci set wireless.radio0.channel={channel}',
                  'uci set wireless.radio0.disabled=0']
        for name in ('key', 'key1', 'wpa_group_rekey', 'bssid'):
            script.append(f'uci -q delete wireless.default_radio0.{name} || true')
        script += [f'uci set wireless.default_radio0.{name}={shlex.quote(str(value))}'
                   for name, value in options.items()]
        script += ['uci commit wireless', 'wifi down', 'wifi up']
        self.sh('; '.join(script), timeout=90)

    def access_point(self, ssid, key, encryption='psk2+ccmp', channel=6, rekey=None):
        options = {'mode': 'ap', 'network': 'lan', 'ssid': ssid, 'encryption': encryption}
        if encryption.startswith('wep'):
            options.update(key='1', key1=f's:{key}')
        else:
            options['key'] = key
        if rekey:
            options['wpa_group_rekey'] = rekey
        self._wireless(channel, options)
        wait_for('router AP up', lambda: ssid in self.sh(
            'iw dev wlan0 info', check=False).stdout, 40, 2)

    def client(self, ssid, key):
        self._wireless(6, {'mode': 'sta', 'network': 'wwan', 'ssid': ssid,
                           'encryption': 'psk2', 'key': key})

    def reboot(self):
        self.sh('(sleep 1; reboot) </dev/null >/dev/null 2>&1 &')


# ------------------------------------------------------------------ adapter

def usb_device():
    for path in Path('/sys/bus/usb/devices').iterdir():
        with contextlib.suppress(OSError):
            if ((path / 'idVendor').read_text().strip(),
                    (path / 'idProduct').read_text().strip()) == USB_ID:
                return path
    return None


def interface():
    """Interface name of the adapter while it is in the initial namespace."""
    device = usb_device()
    if device:
        with contextlib.suppress(OSError):
            for net in device.glob(f'{device.name}:*/net/*'):
                return net.name
    return None


def wait_interface():
    wait_for('adapter interface', interface, 40)
    run(['udevadm', 'settle'], check=False)
    time.sleep(2)
    return wait_for('adapter interface', interface, 20)


def phy_of(name):
    return Path(f'/sys/class/net/{name}/phy80211/name').read_text().strip()


def install_firmware(image):
    shutil.copyfile(IMAGES[image], FIRMWARE)
    if sha256(FIRMWARE) != sha256(IMAGES[image]):
        raise Fail('installed firmware does not match the candidate')


def load_module(variant, state, upstream_ko=None):
    netns_destroy()
    run(['rmmod', 'mt7601u'], check=False)
    if variant == 'intree':
        run(['modprobe', 'mt7601u'])
    else:
        run(['modprobe', 'mac80211'])
        path = upstream_ko if variant == 'upstream' else REPO_KO
        run(['insmod', str(path), *(['wowlan=1'] if variant == 'repo' else [])])
    state['module_changed'] = True
    state.save()
    settle_adapter()


def settle_adapter():
    """Wait until the device number stops changing."""
    seen = []

    def stable():
        device = usb_device()
        number = None
        with contextlib.suppress(OSError):
            number = device and (device / 'devnum').read_text()
        seen.append(number if number and interface() else None)
        return len(seen) >= 5 and seen[-1] and len(set(seen[-5:])) == 1

    if usb_device():
        wait_for('adapter to settle after the driver change', stable, 40)


def kernel_log(since):
    return run(['journalctl', '-k', '--no-pager', '-o', 'short-precise',
                f'--since=@{int(since)}'], check=False).stdout


def kernel_errors(text):
    bad = re.compile(r'mt7601u.*(error|fail|timed? ?out|warn)|WARNING:.*mt7601u|BUG:|Oops',
                     re.IGNORECASE)
    lines = text.splitlines()
    # After a replug, start at the new device: earlier lines are the old firmware's.
    loads = [i for i, line in enumerate(lines) if 'Build time:' in line]
    if loads:
        starts = [i for i in range(loads[-1]) if re.search(r'new \S+-speed USB device', lines[i])]
        lines = lines[starts[-1] if starts else 0:]
    found, unplugged = [], False
    for line in lines:
        if 'USB disconnect' in line:
            unplugged = True
        elif re.search(r'new \S+-speed USB device', line):
            unplugged = False
        if bad.search(line) and not (unplugged and 'did not stop' in line):
            found.append(line)
    return found[:20]


def cold_start(image):
    """Install an image and have the user replug, so BootROM loads it."""
    install_firmware(image)
    netns_destroy()
    stamp = IMAGES[image].read_bytes()[16:28].decode('ascii')
    since = time.time()
    print(f'\a\n>>> UNPLUG the MT7601U adapter and PLUG it back in (next image: {image})',
          flush=True)
    notify('Replug the MT7601U adapter',
           f'Unplug it and plug it back in. Next image: {image}', urgent=True)
    wait_for(f'a cold load of build {stamp}',
             lambda: f'Build time: {stamp}' in kernel_log(since), 7 * 86400)
    dismiss_notification()
    name = wait_interface()
    return name


def usb_node():
    device = usb_device()
    return '/dev/bus/usb/%03d/%03d' % (int((device / 'busnum').read_text()),
                                       int((device / 'devnum').read_text()))


class ControlTransfer(ctypes.Structure):
    _fields_ = [('request_type', ctypes.c_uint8), ('request', ctypes.c_uint8),
                ('value', ctypes.c_uint16), ('index', ctypes.c_uint16),
                ('length', ctypes.c_uint16), ('timeout', ctypes.c_uint32),
                ('data', ctypes.c_void_p)]


USBDEVFS_CONTROL = 0xc0005500 | ctypes.sizeof(ControlTransfer) << 16


def control(request_type, request, index, length, value=0):
    """One vendor control transfer to the adapter."""
    buffer = ctypes.create_string_buffer(max(length, 1))
    transfer = ControlTransfer(request_type, request, value, index, length, 1000,
                               ctypes.cast(buffer, ctypes.c_void_p))
    handle = os.open(usb_node(), os.O_RDWR)
    try:
        fcntl.ioctl(handle, USBDEVFS_CONTROL, transfer)
    finally:
        os.close(handle)
    return buffer.raw[:length]


def register_read(offset):
    """The vendor request the driver uses, answered by the firmware."""
    return int.from_bytes(control(0xc0, 7, offset, 4), 'little')


def register_write(offset, value):
    """As the driver writes a register: two 16-bit halves carried in wValue."""
    control(0x40, 2, offset, 0, value & 0xffff)
    control(0x40, 2, offset + 2, 0, value >> 16)


def log_text(header, data):
    """The verbose firmware's character ring (LOGGING.md), oldest first."""
    magic, written = struct.unpack_from('<II', header)
    if magic != 0x4d544c47:
        return None
    if written > len(data):
        at = written % len(data)
        data = data[at:] + data[:at]
    return data[:min(written, len(data))].decode(errors='replace')


def firmware_log():
    """Open verbose images only; others do not serve it."""
    try:
        control(0x40, 0x20, 0, 0)  # memory reads start at address 0
        header = control(0xc0, 0x23, 0xd000, 16)
        if struct.unpack_from('<I', header)[0] != 0x4d544c47:
            return None
        data = b''.join(control(0xc0, 0x23, 0xd010 + o, 64) for o in range(0, 4096, 64))
        return log_text(header, data)
    except (OSError, TypeError):
        return None


def usb_reset():
    with open(usb_node(), 'wb') as handle:
        try:
            fcntl.ioctl(handle, USBDEVFS_RESET, 0)
        except OSError as error:
            if error.errno != errno.ENODEV:
                raise
            return True
    return False


# ------------------------------------------------- NetworkManager / netns

def nm_unmanage(name):
    NM_CONF.parent.mkdir(parents=True, exist_ok=True)
    NM_CONF.write_text(f'[keyfile]\nunmanaged-devices=interface-name:{name}\n')
    run(['nmcli', 'general', 'reload'])
    run(['nmcli', 'device', 'set', name, 'managed', 'no'], check=False)
    time.sleep(2)


def nm_manage(name):
    NM_CONF.unlink(missing_ok=True)
    run(['nmcli', 'general', 'reload'])
    time.sleep(1)
    run(['nmcli', 'device', 'set', name, 'managed', 'yes'], check=False)


def netns_destroy():
    if NS not in run(['ip', 'netns', 'list']).stdout.split():
        return
    for pid in run(['ip', 'netns', 'pids', NS], check=False).stdout.split():
        with contextlib.suppress(OSError):
            os.kill(int(pid), signal.SIGTERM)
    time.sleep(1)
    run(['ip', 'netns', 'del', NS], check=False)
    time.sleep(2)


def netns_create(name):
    netns_destroy()
    nm_unmanage(name)
    RUN.mkdir(mode=0o700, exist_ok=True)
    phy = phy_of(name)
    run(['ip', 'netns', 'add', NS])
    run(['iw', 'phy', phy, 'set', 'netns', 'name', NS])
    ns('ip', 'link', 'set', 'lo', 'up')
    ns('ip', 'link', 'set', name, 'up')
    return phy


class Station:
    """The adapter as a client inside the namespace."""

    def __init__(self, name, ssid, key, host_ip, results_dir, security='ccmp'):
        self.name, self.ssid, self.key = name, ssid, key
        self.host_ip, self.security = host_ip, security
        self.wpa_log = results_dir / 'wpa_supplicant.log'

    def start(self):
        netns_create(self.name)
        scan = ''
        for _ in range(5):
            scan = ns('iw', 'dev', self.name, 'scan', check=False, timeout=30).stdout
            if f'SSID: {self.ssid}' in scan:
                break
            time.sleep(3)
        else:
            raise Fail('test SSID not found in scan')
        if self.security == 'wep':
            ns('iw', 'dev', self.name, 'connect', self.ssid, 'keys', f'd:0:{self.key}')
        else:
            proto, cipher = {'ccmp': ('RSN', 'CCMP'), 'wpa-tkip': ('WPA', 'TKIP'),
                             'wpa2-tkip': ('RSN', 'TKIP')}[self.security]
            config = RUN / 'wpa.conf'
            config.write_text(
                f'ctrl_interface={RUN}/wpa\nnetwork={{\n ssid="{self.ssid}"\n psk="{self.key}"\n'
                f' key_mgmt=WPA-PSK\n proto={proto}\n pairwise={cipher}\n group={cipher}\n}}\n')
            config.chmod(0o600)
            ns('wpa_supplicant', '-B', '-t', '-i', self.name, '-c', str(config),
               '-f', str(self.wpa_log))
        self.wait_connected()
        self.dhcp()

    def connected(self):
        if self.security == 'wep':
            return 'Connected to' in ns('iw', 'dev', self.name, 'link', check=False).stdout
        status = ns('wpa_cli', '-p', f'{RUN}/wpa', '-i', self.name, 'status', check=False).stdout
        return 'wpa_state=COMPLETED' in status

    def wait_connected(self, timeout=45):
        wait_for('association', self.connected, timeout)

    def wpa(self, command):
        ns('wpa_cli', '-p', f'{RUN}/wpa', '-i', self.name, command)

    def dhcp(self):
        script = QUAL / 'udhcpc.sh'  # /run is mounted noexec
        script.write_text('#!/bin/sh\n[ "$1" = bound ] || [ "$1" = renew ] || exit 0\n'
                          'ip addr flush dev "$interface"\n'
                          'ip addr add "$ip/$mask" dev "$interface"\n')
        script.chmod(0o700)
        ns('busybox', 'udhcpc', '-i', self.name, '-n', '-q', '-f', '-t', '8', '-s', str(script))
        # udhcpc succeeds even if its script fails; that is not a firmware result.
        if ' inet ' not in ns('ip', '-4', '-o', 'addr', 'show', self.name).stdout:
            raise RuntimeError('DHCP lease obtained but no address was configured')

    def address(self):
        out = ns('ip', '-4', '-o', 'addr', 'show', self.name).stdout
        return re.search(r'inet ([\d.]+)', out).group(1)

    def ping(self, count=20, interval='0.2'):
        out = ns('ping', '-c', str(count), '-i', interval, '-W', '2', self.host_ip,
                 check=False, timeout=count * 12 + 20).stdout
        match = re.search(r'(\d+) received', out)
        return int(match.group(1)) if match else 0

    def flow(self, seconds, reverse=False, udp=False):
        return iperf(['ip', 'netns', 'exec', NS, 'iperf3'], self.host_ip, seconds, reverse, udp)


# ------------------------------------------------------------------- iperf3

def parse_iperf(text, udp):
    data = json.loads(text)
    if data.get('error'):
        return {'mbps': 0.0, 'error': data['error']}
    end = data['end']
    received = end.get('sum_received')
    if received and received.get('bits_per_second'):
        bits = received['bits_per_second']
    else:
        total = end['sum']
        bits = total['bits_per_second'] * (1 - total.get('lost_percent', 0) / 100)
    result = {'mbps': round(bits / 1e6, 2)}
    if udp:
        result['lost_percent'] = round(end.get('sum', received or {}).get('lost_percent', 0), 2)
    return result


def iperf(client, server, seconds, reverse, udp, executor=None):
    args = ['-c', server, '-p', str(IPERF_PORT), '-t', str(seconds), '-J',
            *(['-R'] if reverse else []), *(['-u', '-b', '5M'] if udp else [])]
    retried = []
    while True:
        time.sleep(1)
        started = time.monotonic()
        if executor:
            done = executor(shlex.join([*client, *args]), check=False, timeout=seconds + 30)
        else:
            done = run([*client, *args], check=False, timeout=seconds + 30)
        try:
            result = parse_iperf(done.stdout, udp)
        except (ValueError, KeyError):
            result = {'mbps': 0.0, 'error': (done.stderr or 'no result').strip()[-200:]}
        setup_error = (time.monotonic() - started < 10 and re.search(
            'Connection refused|Connection reset by peer|server is busy',
            result.get('error', '')))
        if not setup_error or len(retried) == 2:
            if retried:
                result['retried'] = retried
            return result
        retried.append(result['error'])
        time.sleep(2)


@contextlib.contextmanager
def iperf_server(prefix, bind):
    process = subprocess.Popen([*prefix, 'iperf3', '-s', '-B', bind, '-p', str(IPERF_PORT)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    try:
        if process.poll() is not None:
            raise Fail('iperf3 server did not start')
        yield
    finally:
        process.terminate()
        process.wait(timeout=10)


def passing(flows):
    return all(not f.get('error') and f['mbps'] >= GATE_MBPS for f in flows.values())


# ------------------------------------------------------------ station tests

def traffic(station, seconds):
    with iperf_server([], station.host_ip):
        return {'tcp_up': station.flow(seconds), 'tcp_down': station.flow(seconds, reverse=True),
                'udp_up': station.flow(seconds, udp=True),
                'udp_down': station.flow(seconds, reverse=True, udp=True)}


def after_recovery(station, seconds):
    pings = station.ping()
    with iperf_server([], station.host_ip):
        flow = station.flow(seconds)
    return {'pings_of_20': pings, 'tcp_up': flow,
            'ok': pings >= 19 and passing({'tcp_up': flow})}


def test_cold(ctx, station):
    flows = traffic(station, ctx.duration(35, 6))
    return passing(flows), flows


def test_recovery(ctx, station):
    seconds, data = ctx.duration(35, 6), {}
    station.wpa('disconnect')
    time.sleep(3)
    station.wpa('reconnect')
    station.wait_connected()
    data['supplicant_reconnect'] = after_recovery(station, seconds)

    ns('ip', 'link', 'set', station.name, 'down')
    time.sleep(3)
    ns('ip', 'link', 'set', station.name, 'up')
    station.wpa('reconnect')
    station.wait_connected()
    station.dhcp()
    data['interface_cycle'] = after_recovery(station, seconds)

    netns_destroy()
    wait_interface()
    reenumerated = usb_reset()
    time.sleep(3)
    station.name = wait_interface()
    station.start()
    data['usb_reset'] = after_recovery(station, seconds)
    data['usb_reset']['reenumerated'] = reenumerated
    return all(item['ok'] for item in data.values()), data


class Broadcasts:
    """Group-addressed frames from the wired side, counted by the adapter."""

    def __init__(self, host_ip):
        self.target = host_ip.rsplit('.', 1)[0] + '.255'
        self.sent, self.stop = 0, threading.Event()

    def __enter__(self):
        code = ('import socket,time\n'
                's=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)\n'
                f's.bind(("",{BCAST_PORT}))\n'
                'while True:\n s.recv(64); print(time.time(),flush=True)\n')
        self.receiver = subprocess.Popen(['ip', 'netns', 'exec', NS, sys.executable, '-c', code],
                                         stdout=subprocess.PIPE, text=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.sender = threading.Thread(target=self._send, daemon=True)
        self.sender.start()
        return self

    def _send(self):
        while not self.stop.wait(1):
            with contextlib.suppress(OSError):
                self.sock.sendto(b'mtqual', (self.target, BCAST_PORT))
                self.sent += 1

    def __exit__(self, *_):
        self.stop.set()
        self.sender.join()
        self.sock.close()
        self.receiver.terminate()
        self.times = [float(line) for line in self.receiver.communicate()[0].split()]


def soak_segments(seconds, segment, one_flow):
    """Alternate directions until the soak time is used up."""
    segments, end, reverse = [], time.monotonic() + seconds, False
    while time.monotonic() < end - 1:
        result = one_flow(segment, reverse)
        result['reverse'] = reverse
        segments.append(result)
        reverse = not reverse
        if result.get('error'):
            time.sleep(5)
    return segments


def summarize_segments(segments, tx_when_reverse):
    bad = [s for s in segments if s.get('error') or s['mbps'] < GATE_MBPS]
    rates = [s['mbps'] for s in segments]
    def mean(values):
        values = [v for v in values if v]
        return round(sum(values) / len(values), 2) if values else None

    return {'retried_segments': sum('retried' in s for s in segments),
            'card_tx_mbps': mean([s['mbps'] for s in segments
                                  if s['reverse'] == tx_when_reverse]),
            'card_rx_mbps': mean([s['mbps'] for s in segments
                                  if s['reverse'] != tx_when_reverse]),
            'segments': len(segments), 'failed_segments': len(bad),
            'min_mbps': min(rates, default=0),
            'failures': bad[:10]}


def broadcasts_after_rekey(rekeys, received, observed_until):
    """Broadcasts received after the last rekey that left time to receive any."""
    observable = [t for t in rekeys if t < observed_until]
    return sum(t > observable[-1] + 1 for t in received) if observable else 0


def test_soak(ctx, station):
    """Traffic soak while the AP renews the group key every 60 seconds."""
    seconds = ctx.duration(900, 150)
    ctx.router.access_point(ctx.ssid, ctx.key, rekey=60)
    station.start()
    offset = station.wpa_log.stat().st_size
    with iperf_server([], station.host_ip), Broadcasts(station.host_ip) as group:
        segments = soak_segments(seconds, ctx.duration(60, 20),
                                 lambda s, r: station.flow(s, reverse=r))
    # A rekey in the final seconds leaves no time to observe a broadcast after it.
    observed_until = time.time() - 10
    (station.wpa_log.parent / 'broadcast-times.json').write_text(json.dumps(group.times))
    events = station.wpa_log.read_bytes()[offset:].decode(errors='replace')
    rekeys = [float(t) for t in re.findall(r'^(\d+\.\d+): .*Group rekeying completed',
                                           events, re.MULTILINE)]
    data = summarize_segments(segments, tx_when_reverse=False)
    data.update(group_rekeys=len(rekeys), disconnects=events.count('CTRL-EVENT-DISCONNECTED'),
                broadcasts_sent=group.sent, broadcasts_received=len(group.times),
                broadcasts_after_last_rekey=broadcasts_after_rekey(
                    rekeys, group.times, observed_until))
    ok = (not data['failed_segments'] and not data['disconnects']
          and len(rekeys) >= max(1, seconds // 60 - 2)
          and len(group.times) >= 0.8 * group.sent and data['broadcasts_after_last_rekey'] > 0)
    return ok, data


def test_idle(ctx, station):
    ns('iw', 'dev', station.name, 'set', 'power_save', 'on', check=False)
    setting = ns('iw', 'dev', station.name, 'get', 'power_save', check=False).stdout.strip()
    count = ctx.duration(60, 6)
    received = station.ping(count, '10')
    return received >= 0.95 * count, {'pings_sent': count, 'pings_received': received,
                                      'iw_reports': setting,
                                      'note': 'in-tree driver does not advertise SUPPORTS_PS'}


def test_cipher(ctx, name, results_dir, cipher):
    encryption, security, key = {
        'wpa-tkip': ('psk+tkip', 'wpa-tkip', ctx.key),
        'wpa2-tkip': ('psk2+tkip', 'wpa2-tkip', ctx.key),
        'wep40': ('wep-open', 'wep', ctx.key[:5]),
        'wep104': ('wep-open', 'wep', ctx.key[:13]),
    }[cipher]
    try:
        ctx.router.access_point(ctx.ssid, key, encryption=encryption)
    except Fail as error:
        return None, {'not_run': f'router did not bring up {encryption}: {error}'}
    station = Station(name, ctx.ssid, key, ctx.host_ip, results_dir, security)
    station.start()
    pings = station.ping()
    with iperf_server([], ctx.host_ip):
        flows = {'tcp_up': station.flow(ctx.duration(15, 5)),
                 'tcp_down': station.flow(ctx.duration(15, 5), reverse=True)}
    # No rate gate: TKIP and WEP run without 802.11n rates.
    ok = pings >= 19 and all(not f.get('error') and f['mbps'] > 0.5 for f in flows.values())
    return ok, {'pings_of_20': pings, **flows}


# ------------------------------------------------------ hardware-key evidence

# Register addresses and cipher numbers from the mt7601u driver (regs.h).
WCID_ATTR, SKEY_MODE = 0xa800, 0xb000
CIPHER_MODE = {'wep40': 1, 'wep104': 2, 'wpa-tkip': 3, 'wpa2-tkip': 3, 'ccmp': 4}
LLC = b'\xaa\xaa\x03'


def usb_transfers(records, bus, device):
    """(endpoint, 'S' or 'C', data) of this device's bulk transfers.

    Each record is one read() of /dev/usbmonN: the usbmon_packet header
    followed by len_cap bytes of data.
    """
    for record in records:
        if len(record) < 48:
            continue
        event, kind, endpoint, number = record[8:12]
        captured = struct.unpack_from('<I', record, 36)[0]
        if (kind != 3 or number != device or struct.unpack_from('<H', record, 12)[0] != bus
                or not 0 < captured <= len(record) - 48):
            continue
        yield endpoint, chr(event), record[len(record) - captured:]


def data_header(frame):
    """802.11 header length of a protected data frame that carries a body, else None."""
    if len(frame) < 24 or (frame[0] >> 2) & 3 != 2 or frame[0] & 0x40 or not frame[1] & 0x40:
        return None
    length = 24 + (6 if frame[1] & 3 == 3 else 0)
    if frame[0] & 0x80:  # QoS, plus HT control when the order bit is set
        length += 2 + (4 if frame[1] & 0x80 else 0)
    return length


def readable(body):
    """An LLC/SNAP header where plaintext puts it, allowing for IV or A-MSDU."""
    return any(body[o:o + 3] == LLC for o in (0, 4, 8, 14, 18, 22))


def key_evidence(transfers):
    """Count what the host handed to the MAC and what the MAC handed back."""
    stats = dict.fromkeys(('tx_protected', 'tx_plaintext_to_mac', 'rx_unicast',
                           'rx_unicast_decrypted', 'rx_group', 'rx_group_decrypted',
                           'rx_decrypted_readable', 'rx_icv_or_mic_errors'), 0)
    wcids, group_keys = {}, set()
    for endpoint, event, data in transfers:
        if not endpoint & 0x80 and event == 'S' and len(data) > 24:
            info = struct.unpack_from('<I', data)[0]
            if info >> 30 or (info >> 27) & 7:  # not a WLAN packet (MCU command)
                continue
            frame = data[24:]  # after DMA info and TXWI
            header = data_header(frame)
            if header is None:
                continue
            stats['tx_protected'] += 1
            stats['tx_plaintext_to_mac'] += readable(frame[header + header % 4:])
            wcids[data[9]] = wcids.get(data[9], 0) + 1
        elif endpoint == 0x84 and event == 'C':
            position = 0
            while position + 36 <= len(data):
                length = struct.unpack_from('<H', data, position)[0]
                if not length or length % 4 or position + 8 + length > len(data):
                    break
                segment = data[position:position + 8 + length]
                position += 8 + length
                info, control = struct.unpack_from('<II', segment, 4)
                pad = 2 if info & (1 << 14) else 0
                frame = segment[32:32 + ((control >> 16) & 0xfff) + pad]
                header = data_header(frame)
                if header is None or not info & (1 << 7):  # only our BSS
                    continue
                kind = 'rx_group' if frame[4] & 1 else 'rx_unicast'
                stats[kind] += 1
                stats['rx_icv_or_mic_errors'] += bool(info & (3 << 9))
                if info & (1 << 16):
                    stats[kind + '_decrypted'] += 1
                    stats['rx_decrypted_readable'] += readable(frame[header + pad:])
                    if kind == 'rx_group':
                        group_keys.add((control >> 8) & 3)
    stats['station_slot'] = max(wcids, key=wcids.get) if wcids else None
    stats['group_key_ids'] = sorted(group_keys)
    return stats


def key_verdict(stats, security, registers):
    mode = CIPHER_MODE[security]
    decrypted = stats['rx_unicast_decrypted'] + stats['rx_group_decrypted']
    checks = {
        'tx_encrypted_by_hardware':
            stats['tx_protected'] > 0 and stats['tx_plaintext_to_mac'] == stats['tx_protected'],
        'rx_unicast_decrypted_by_hardware':
            stats['rx_unicast'] > 0
            and stats['rx_unicast_decrypted'] >= 0.99 * stats['rx_unicast'],
        'rx_group_decrypted_by_hardware':
            stats['rx_group'] > 0 and stats['rx_group_decrypted'] >= 0.99 * stats['rx_group'],
        'decrypted_frames_readable': stats['rx_decrypted_readable'] >= 0.99 * decrypted,
        'no_icv_or_mic_errors': not stats['rx_icv_or_mic_errors'],
        'shared_key_table_mode': mode in registers['shared_modes'],
    }
    if not security.startswith('wep'):  # WEP uses only the shared keys
        checks['pairwise_slot_mode'] = (registers['pairwise_mode'] == mode
                                        and registers['pairwise_flag'])
    if security == 'ccmp':
        checks['group_renewal_decrypted'] = len(stats['group_key_ids']) >= 2
    return checks


def read_register(phy, address):
    base = Path(f'/sys/kernel/debug/ieee80211/{phy}/mt7601u')
    (base / 'regidx').write_text(str(address))
    return int((base / 'regval').read_text(), 0)


def key_registers(phy, slot):
    """Cipher modes only. Key material registers are never read."""
    shared = read_register(phy, SKEY_MODE)
    attributes = read_register(phy, WCID_ATTR + 4 * slot)
    return {'shared_modes': [(shared >> (4 * i)) & 15 for i in range(4)],
            'pairwise_mode': ((attributes >> 1) & 7) | (((attributes >> 10) & 1) << 3),
            'pairwise_flag': bool(attributes & 1)}


class UsbCapture:
    """usbmon capture held in memory: it contains plaintext, so it is never saved.

    Read directly, because AppArmor forbids signalling tcpdump to stop it.
    """

    def __enter__(self):
        device = usb_device()
        self.bus = int((device / 'busnum').read_text())
        self.device = int((device / 'devnum').read_text())
        self.fd = os.open(f'/dev/usbmon{self.bus}', os.O_RDONLY | os.O_NONBLOCK)
        with contextlib.suppress(OSError):  # a larger ring drops fewer events
            fcntl.ioctl(self.fd, MON_IOCT_RING_SIZE, 1 << 20)
        self.records, self.stop = [], threading.Event()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()
        return self

    def _read(self):
        while not self.stop.is_set():
            if not select.select([self.fd], [], [], 0.2)[0]:
                continue
            with contextlib.suppress(BlockingIOError):
                while not self.stop.is_set():
                    record = os.read(self.fd, 1 << 20)
                    if len(record) >= 48 and record[11] == self.device:
                        self.records.append(record)

    def __exit__(self, *_):
        self.stop.set()
        self.reader.join(timeout=20)
        os.close(self.fd)


def test_keys(ctx, name, results_dir, security):
    encryption, station_mode, key = {
        'ccmp': ('psk2+ccmp', 'ccmp', ctx.key),
        'wpa-tkip': ('psk+tkip', 'wpa-tkip', ctx.key),
        'wpa2-tkip': ('psk2+tkip', 'wpa2-tkip', ctx.key),
        'wep40': ('wep-open', 'wep', ctx.key[:5]),
        'wep104': ('wep-open', 'wep', ctx.key[:13]),
    }[security]
    ctx.router.access_point(ctx.ssid, key, encryption=encryption,
                            rekey=30 if security == 'ccmp' else None)
    station = Station(name, ctx.ssid, key, ctx.host_ip, results_dir, station_mode)
    station.start()
    phy = 'phy' + re.search(r'wiphy (\d+)', ns('iw', 'dev', station.name, 'info').stdout).group(1)
    # Long enough for two group renewals with CCMP.
    end = time.monotonic() + (75 if security == 'ccmp' else 20)
    pings = [0, 0]
    with UsbCapture() as capture, Broadcasts(station.host_ip):
        while time.monotonic() < end:
            pings[0] += 10
            pings[1] += station.ping(10)
    stats = key_evidence(usb_transfers(capture.records, capture.bus, capture.device))
    if stats['station_slot'] is None or not stats['rx_unicast']:
        raise RuntimeError(f'capture parsed no protected traffic: {stats}')
    registers = key_registers(phy, stats['station_slot'])
    checks = key_verdict(stats, security, registers)
    return all(checks.values()), {'checks': checks, **stats, **registers,
                                  'pings': f'{pings[1]} of {pings[0]}'}


# ---------------------------------------------- tests under NetworkManager

def nm_link(name, ctx):
    link = run(['iw', 'dev', name, 'link'], check=False).stdout
    if f'SSID: {ctx.ssid}' not in link:
        return {'associated': False, 'address': None, 'ping': False}
    out = run(['ip', '-4', '-o', 'addr', 'show', name], check=False).stdout
    match = re.search(r'inet ([\d.]+)', out)
    ping = match and not run(['ping', '-I', name, '-c', '1', '-W', '1', ctx.router.address],
                             check=False).returncode
    return {'associated': True, 'address': match.group(1) if match else None, 'ping': bool(ping)}


def nm_connect(ctx, name):
    netns_destroy()
    name = wait_interface()
    nm_manage(name)
    run(['nmcli', 'connection', 'delete', NM_PROFILE], check=False)
    run(['nmcli', 'connection', 'add', 'save', 'no', 'type', 'wifi', 'ifname', name,
         'con-name', NM_PROFILE, 'ssid', ctx.ssid, 'wifi-sec.key-mgmt', 'wpa-psk',
         'wifi-sec.psk', ctx.key, 'ipv4.never-default', 'yes', 'ipv4.route-metric', '20000',
         'ipv6.method', 'disabled', 'connection.autoconnect', 'yes',
         'connection.autoconnect-priority', '100'])
    time.sleep(3)
    wait_for('NetworkManager activation', lambda: not run(
        ['nmcli', '-w', '30', 'connection', 'up', NM_PROFILE], check=False).returncode, 90, 5)
    wait_for('ping over the adapter', lambda: nm_link(name, ctx)['ping'], 30)
    return name


def count_pings(name, target, count=20):
    out = run(['ping', '-I', name, '-c', str(count), '-i', '0.2', '-W', '2', target],
              check=False, timeout=90).stdout
    match = re.search(r'(\d+) received', out)
    return int(match.group(1)) if match else 0


def test_router_reboot(ctx, name, channel):
    """Nobody touches the adapter or NetworkManager during this test."""
    ctx.router.access_point(ctx.ssid, ctx.key)
    wait_for('ping before reboot', lambda: nm_link(name, ctx)['ping'], 90)
    # Saved but not applied: the router comes back on this channel.
    ctx.router.sh(f'uci set wireless.radio0.channel={channel}; uci commit wireless')
    start = time.monotonic()
    ctx.router.reboot()
    wait_for('link loss', lambda: not nm_link(name, ctx)['ping'], 60, 0.5)
    lost = time.monotonic()
    wait_for('disassociation', lambda: not nm_link(name, ctx)['associated'], 60, 0.5)
    data = {'disassociated_s_after_loss': round(time.monotonic() - lost, 1)}
    for field, label in (('associated', 'reassociated'), ('address', 'dhcp_lease'),
                         ('ping', 'ping_restored')):
        try:
            wait_for(label, lambda: nm_link(name, ctx)[field], 240 - (time.monotonic() - start))
        except Fail:
            data['final_state'] = nm_link(name, ctx)
            data['nm_state'] = run(['nmcli', '-t', '-f', 'DEVICE,STATE,CONNECTION', 'device'],
                                   check=False).stdout
            return False, data
        data[f'{label}_s_after_loss'] = round(time.monotonic() - lost, 1)
    freq = re.search(r'freq: (\d+)', run(['iw', 'dev', name, 'link'], check=False).stdout)
    data['freq_after_mhz'] = int(freq.group(1)) if freq else None
    data['pings_of_20'] = count_pings(name, ctx.router.address)
    wait_for('router SSH', ctx.router.alive, 120, 3)
    return data['pings_of_20'] >= 19, data


def suspended_seconds():
    return time.clock_gettime(time.CLOCK_BOOTTIME) - time.clock_gettime(time.CLOCK_MONOTONIC)


def freeze(seconds):
    """Suspend through systemd, with an RTC alarm to wake up again."""
    print('\a\n>>> THIS COMPUTER WILL SUSPEND IN 20 SECONDS. Save your work. It should wake by '
          f'itself within {seconds} s.\n>>> Ctrl-C now stops the run.', flush=True)
    notify('This computer will SUSPEND in 20 seconds',
           f'Save your work. It should wake by itself within {seconds} s. '
           'Press Ctrl-C in the test terminal to stop.', urgent=True)
    time.sleep(20)
    os.sync()
    before = suspended_seconds()
    run(['rtcwake', '-m', 'no', '-s', str(seconds)])
    run(['systemctl', 'suspend'])
    wait_for('suspend and resume', lambda: suspended_seconds() - before > 1, 120)
    time.sleep(3)
    dismiss_notification()
    return round(suspended_seconds() - before, 1)


def detach_if_broken(since):
    """After a resume: a failing adapter is detached before it can stall networking."""
    time.sleep(8)
    if not re.search(r'mt7601u .*(failed:-\d+|resume error)', kernel_log(since)):
        return False
    device = usb_device()
    print('\a\n>>> The adapter failed after resume. UNPLUG it now.', flush=True)
    notify('Unplug the MT7601U adapter', 'It failed after resume.', urgent=True)
    if device:
        with contextlib.suppress(OSError):
            (DRIVER / 'unbind').write_text(f'{device.name}:1.0')
    wait_for('unplug', lambda: not usb_device(), 600)
    dismiss_notification()
    return True


def test_suspend(ctx, name):
    cycles = []
    for _ in range(1 if ctx.smoke else 3):
        wait_for('ping before suspend', lambda: nm_link(name, ctx)['ping'], 60)
        since = time.time()
        slept = freeze(30)
        if detach_if_broken(since):
            cycles.append({'slept_s': slept, 'adapter_failed': True, 'pings_of_20': 0})
            break
        resumed = time.monotonic()
        try:
            wait_for('adapter', interface, 30)
            wait_for('ping after resume', lambda: nm_link(name, ctx)['ping'], 120)
            cycle = {'slept_s': slept, 'ping_restored_s': round(time.monotonic() - resumed, 1),
                     'pings_of_20': count_pings(name, ctx.router.address)}
        except Fail as error:
            cycle = {'slept_s': slept, 'error': str(error), 'pings_of_20': 0}
        cycles.append(cycle)
    return all(c['pings_of_20'] >= 19 for c in cycles), {'cycles': cycles}


# ------------------------------------------- USB suspend of the adapter only

DRIVER = Path('/sys/bus/usb/drivers/mt7601u')


def firmware_answers():
    """Chip revision and the firmware-running mailbox, or the USB error."""
    try:
        return {'chip': f'{register_read(0x0000):08x}', 'mcu_com_reg0': register_read(0x0730)}
    except (OSError, TypeError) as error:
        return {'error': str(error)}


WLAN_FUN_CTRL = 0x0080
WLAN_EN, WLAN_CLK_EN = 1, 2


def wlan_on():
    """The register accesses of the driver's resume (mt7601u_chip_onoff), up to the MAC.

    Rebinding the driver is not the same: it resets the bus first, which ends a USB
    suspend in the firmware and hides a failure here.
    """
    value = register_read(WLAN_FUN_CTRL)
    register_write(WLAN_FUN_CTRL, value)
    register_write(WLAN_FUN_CTRL, value | WLAN_EN | WLAN_CLK_EN)
    time.sleep(0.05)
    return {'cmb_ctrl': f'{register_read(0x0020):08x}', 'mac': f'{register_read(0x1000):08x}'}


def wlan_off():
    register_write(WLAN_FUN_CTRL, register_read(WLAN_FUN_CTRL) & ~WLAN_EN)


def suspend_cycle(cycle, power, results_dir, data):
    """Suspend and resume the port, then turn WLAN on. Returns an error, or None."""
    (power / 'autosuspend_delay_ms').write_text('0')
    (power / 'control').write_text('auto')
    wait_for('port suspend', lambda: (power / 'runtime_status').read_text().strip()
             == 'suspended', 20)
    time.sleep(5)
    (power / 'control').write_text('on')
    # A failure can silence the adapter, so read the log before WLAN in the first cycle.
    # That adds many requests, and the driver makes none, so even cycles go straight on.
    if cycle % 2:
        save_firmware_log(results_dir, data, 'resumed.log')
        # Only a verbose image has this log. Surviving without sleeping proves nothing.
        if 'firmware_saw' in data:
            data.setdefault('slept_while_suspended',
                            data['firmware_saw']['power: sleep mode='] > 0)
    data['wlan_on'] = wlan_on()
    if data['wlan_on']['mac'] in ('00000000', 'ffffffff'):
        return 'no MAC after WLAN was turned on'
    time.sleep(1)
    answers = firmware_answers()
    if answers.get('mcu_com_reg0') != 1:
        return str(answers)
    save_firmware_log(results_dir, data)
    # With WLAN still on, the firmware would sleep differently next time.
    wlan_off()
    return None


def test_usb_suspend(ctx, name, results_dir):
    """Suspend and resume only the adapter's USB port; this computer stays awake."""
    device = usb_device()
    interface_id = f'{device.name}:1.0'
    power = device / 'power'
    number = (device / 'devnum').read_text().strip()
    data = {'before': firmware_answers(), 'cycles': 0}
    if 'error' in data['before']:
        raise RuntimeError(f'no register access before suspending: {data["before"]}')
    # As on system suspend, the driver shuts the radio down first.
    (DRIVER / 'unbind').write_text(interface_id)
    time.sleep(3)
    saved = {n: (power / n).read_text().strip() for n in ('control', 'autosuspend_delay_ms')}
    failure = None
    try:
        for cycle in range(1, ctx.args.cycles + 1):
            try:
                failure = suspend_cycle(cycle, power, results_dir, data)
            except Fail as error:
                if not data['cycles']:
                    return None, {**data, 'not_run': f'the port did not suspend: {error}'}
                failure = str(error)
            except (OSError, TypeError) as error:  # silent, or gone from the bus
                failure = str(error)
            if failure:
                failure = f'cycle {cycle}: {failure}'
                break
            data['cycles'] = cycle
    finally:
        for key, value in saved.items():
            with contextlib.suppress(OSError):
                (power / key).write_text(value)
    same = usb_device() is not None and (device / 'devnum').exists() and (
        device / 'devnum').read_text().strip() == number
    data['same_device'] = same
    if failure or not same:
        data['failure'] = failure or 're-enumerated'
        if usb_device():
            post_mortem(results_dir, data)
        # Do not rebind: the driver would keep polling a silent adapter.
        print('\a\n>>> The adapter did not come back. UNPLUG it now.', flush=True)
        notify('Unplug the MT7601U adapter', 'It did not come back from USB suspend.',
               urgent=True)
        wait_for('unplug', lambda: not usb_device(), 600)
        dismiss_notification()
        return False, data
    try:
        (DRIVER / 'bind').write_text(interface_id)
    except OSError:
        data['rebind'] = 're-enumerated (descriptors differ from BootROM)'
        time.sleep(3)
    station = Station(wait_interface(), ctx.ssid, ctx.key, ctx.host_ip, results_dir)
    station.start()
    data['pings_of_10'] = station.ping(10)
    return data['pings_of_10'] >= 9 and data.get('slept_while_suspended', True), data


# ------------------------------------- device suspend without sleeping

PM_TEST = Path('/sys/power/pm_test')
PM_DELAY = Path('/sys/module/suspend/parameters/pm_test_delay')


def save_firmware_log(results_dir, data, filename='firmware.log'):
    log_ring = firmware_log()
    if log_ring:
        (results_dir / filename).write_text(log_ring)
        data['firmware_saw'] = {k: log_ring.count(k) for k in
                                ('Suspend!', 'ResumeIRQ', 'power: sleep mode=', 'power: wake',
                                 'power: resume interrupt', 'power: host back',
                                 'power: bus active', 'power: sleep skipped',
                                 'power: sleep mode=5', 'power: deep xtal=')}


def post_mortem(results_dir, data):
    """The log stays in the adapter's RAM. See whether a port reset revives it."""
    try:
        data['port_reset_reenumerated'] = usb_reset()
    except (OSError, TypeError) as error:
        data['port_reset_error'] = str(error)
    time.sleep(3)
    data['after_port_reset'] = firmware_answers()
    save_firmware_log(results_dir, data)
    # A reset may have rebound the driver; detach it again.
    device = usb_device()
    if device:
        with contextlib.suppress(OSError):
            (DRIVER / 'unbind').write_text(f'{device.name}:1.0')


def test_pm(ctx, name, results_dir):
    """Run the kernel's full device suspend and resume, without entering sleep."""
    name = nm_connect(ctx, name)
    device = usb_device()
    interface_id = f'{device.name}:1.0'
    ctx.state['pm_test'] = PM_DELAY.read_text().strip()
    ctx.state.save()
    print('\a\n>>> In 20 seconds all devices are suspended and resumed. The screen may go '
          'black for about 30 seconds. Save your work.', flush=True)
    notify('Device suspend test in 20 seconds',
           'The screen may go black for about 30 seconds. Save your work.', urgent=True)
    time.sleep(20)
    os.sync()
    since = time.time()
    try:
        PM_TEST.write_text('platform')
        PM_DELAY.write_text('30')
        run(['systemctl', 'suspend'])
        wait_for('resume', lambda: 'PM: suspend exit' in kernel_log(since), 150)
    finally:
        PM_TEST.write_text('none')
        PM_DELAY.write_text(ctx.state['pm_test'])
    dismiss_notification()
    resumed = time.monotonic()
    interface_name = name

    def failing():
        return re.search(r'mt7601u .*(failed:-\d+|resume error)', kernel_log(since))

    time.sleep(8)
    data = {'firmware': firmware_answers()}
    if 'error' not in data['firmware'] and not failing():
        try:
            wait_for('ping after resume',
                     lambda: failing() or nm_link(interface_name, ctx)['ping'], 90)
            if not failing():
                data['pings_of_20'] = count_pings(interface_name, ctx.router.address)
                # Timeouts can start late: watch until 90 s after resume.
                with contextlib.suppress(Fail):
                    wait_for('late failure', failing, 90 - (time.monotonic() - resumed), 3)
        except Fail as error:
            data['no_connection'] = str(error)
    text = kernel_log(since)
    data['usb_errors'] = len(re.findall(r'mt7601u .*failed:-\d+', text))
    data['resume_error'] = 'resume error' in text
    broken = (data['usb_errors'] or data['resume_error'] or 'error' in data['firmware']
              or 'no_connection' in data)
    if not broken:
        save_firmware_log(results_dir, data)
        return data.get('pings_of_20', 0) >= 19, data
    print('\a\n>>> The adapter is misbehaving; detaching its driver. If the computer freezes, '
          'UNPLUG it.', flush=True)
    notify('MT7601U test failed', 'If the computer freezes, unplug the adapter.', urgent=True)
    save_firmware_log(results_dir, data)
    with contextlib.suppress(OSError):
        (DRIVER / 'unbind').write_text(interface_id)
    post_mortem(results_dir, data)
    print('\a\n>>> UNPLUG the adapter now.', flush=True)
    notify('Unplug the MT7601U adapter', 'It failed the device suspend test.', urgent=True)
    wait_for('unplug', lambda: not usb_device(), 600)
    dismiss_notification()
    return False, data


# ----------------------------------------------------------- Wake on WLAN

def enable_usb_wakeup(state):
    """Wake must be allowed on every hub and the controller above the adapter."""
    path = usb_device().resolve()
    changed = state.setdefault('wakeup', [])
    while path != Path('/sys/devices'):
        node = path / 'power' / 'wakeup'
        if node.exists() and node.read_text().strip() == 'disabled':
            changed.append(str(node))
            state.save()
            node.write_text('enabled')
        path = path.parent


def test_wow(ctx, name, results_dir, rekey):
    interval = 30 if rekey else None
    magic_at, alarm = (90, 130) if rekey else (30, 70)
    ctx.router.access_point(ctx.ssid, ctx.key, rekey=interval)
    station = Station(name, ctx.ssid, ctx.key, ctx.router.address, results_dir)
    station.start()
    mac = ns('cat', f'/sys/class/net/{station.name}/address').stdout.strip()
    phy = ns('iw', 'dev', station.name, 'info').stdout
    phy = 'phy' + re.search(r'wiphy (\d+)', phy).group(1)
    ns('iw', 'phy', phy, 'wowlan', 'enable', 'magic-packet')
    enable_usb_wakeup(ctx.state)
    if station.ping(5) < 5:
        raise Fail('no connectivity before suspend')
    events = results_dir / 'iw-events.log'
    with events.open('w') as handle:
        monitor = subprocess.Popen(['ip', 'netns', 'exec', NS, 'stdbuf', '-oL', 'iw', 'event',
                                    '-t'], stdout=handle)
        try:
            # A wrong address first, which must not wake the host.
            ctx.router.sh(f'(sleep 15; etherwake -b -i br-lan 02:11:22:33:44:55; '
                          f'sleep {magic_at - 15}; etherwake -i br-lan {mac}; sleep 3; '
                          f'etherwake -i br-lan {mac}) </dev/null >/dev/null 2>&1 &')
            since = time.time()
            slept = freeze(alarm)
            if detach_if_broken(since):
                return False, {'slept_s': slept, 'adapter_failed': True}
        finally:
            monitor.terminate()
            monitor.wait(timeout=10)
    woke_by_magic = 'magic packet' in events.read_text().lower()
    try:
        station.wait_connected(30)
        pings = station.ping(5)
    except Fail:
        pings = 0
    data = {'slept_s': slept, 'magic_sent_at_s': magic_at, 'rtc_alarm_s': alarm,
            'wake_reason_magic': woke_by_magic, 'pings_of_5': pings,
            'disconnects': station.wpa_log.read_text(errors='replace').count(
                'CTRL-EVENT-DISCONNECTED')}
    ok = woke_by_magic and magic_at - 8 <= slept < alarm - 5 and pings == 5
    if rekey:
        data['note'] = ('limitation check: the Linux patch never sends the keys (WoW config '
                        'type 2) to the firmware, so it cannot answer a rekey during sleep')
        data['survived_rekey'] = ok and not data['disconnects']
        return 'INFO', data
    return ok, data


# --------------------------------------------------------------- AP tests

class AccessPoint:
    def __init__(self, name, ssid, key, results_dir):
        self.name, self.ssid, self.key, self.dir = name, ssid, key, results_dir
        self.processes = []

    def start(self):
        netns_create(self.name)
        ns('ip', 'addr', 'add', f'{AP_NET}.1/24', 'dev', self.name)
        self.start_hostapd()
        self._spawn('dnsmasq', ['dnsmasq', '-k', '--conf-file=/dev/null', '--port=0',
                                '--user=root', f'--interface={self.name}', '--bind-interfaces',
                                f'--dhcp-range={AP_NET}.10,{AP_NET}.50,1h',
                                f'--dhcp-leasefile={RUN}/leases', '--log-dhcp',
                                '--log-facility=-'])

    def _spawn(self, label, command):
        with open(self.dir / f'{label}.log', 'a') as handle:
            process = subprocess.Popen(['ip', 'netns', 'exec', NS, *command],
                                       stdout=handle, stderr=subprocess.STDOUT)
        self.processes.append(process)
        time.sleep(2)
        if process.poll() is not None:
            raise Fail(f'{label} exited; see {label}.log')
        return process

    def start_hostapd(self):
        config = RUN / 'hostapd.conf'
        config.write_text(f'interface={self.name}\ndriver=nl80211\nssid={self.ssid}\n'
                          'hw_mode=g\nchannel=6\nieee80211n=1\nwmm_enabled=1\nwpa=2\n'
                          'wpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\n'
                          f'wpa_passphrase={self.key}\n')
        config.chmod(0o600)
        self.hostapd = self._spawn('hostapd', ['hostapd', '-t', str(config)])

    def restart_hostapd(self):
        self.hostapd.terminate()
        self.hostapd.wait(timeout=10)
        time.sleep(3)
        self.start_hostapd()

    def stop(self):
        for process in self.processes:
            process.terminate()
            with contextlib.suppress(subprocess.TimeoutExpired):
                process.wait(timeout=10)


def wait_router_client(ctx, timeout=90):
    wait_for('router joined the adapter AP', lambda: not ctx.router.sh(
        f'ping -c 1 -W 1 {AP_NET}.1', check=False, timeout=15).returncode, timeout, 2)


def test_ap(ctx, name, results_dir):
    ap = AccessPoint(name, ctx.ssid, ctx.key, results_dir)
    try:
        ap.start()
        ctx.router.client(ctx.ssid, ctx.key)
        wait_router_client(ctx)

        def one_flow(seconds, reverse):
            # Without -R the router transmits and the adapter receives.
            return iperf(['iperf3'], f'{AP_NET}.1', seconds, reverse, False,
                         executor=ctx.router.sh)

        with iperf_server(['ip', 'netns', 'exec', NS], f'{AP_NET}.1'):
            segments = soak_segments(ctx.duration(900, 60), ctx.duration(60, 20), one_flow)
            data = {'soak': summarize_segments(segments, tx_when_reverse=True),
                    'reconnects': [], 'ap_restarts': []}
            for _ in range(1 if ctx.smoke else 5):
                ctx.router.sh('wifi down; wifi up')
                data['reconnects'].append(recovered(ctx))
            for _ in range(1 if ctx.smoke else 2):
                ap.restart_hostapd()
                data['ap_restarts'].append(recovered(ctx))
            data['flow_at_end'] = one_flow(ctx.duration(30, 10), False)
        ok = (not data['soak']['failed_segments'] and passing({'end': data['flow_at_end']})
              and all(data['reconnects']) and all(data['ap_restarts']))
        return ok, data
    finally:
        ap.stop()


def recovered(ctx):
    """Seconds until the router reaches the adapter again, or None."""
    start = time.monotonic()
    try:
        wait_router_client(ctx)
    except Fail:
        return None
    return round(time.monotonic() - start, 1)


# ----------------------------------------------------------------- runner

class Context:
    def __init__(self, args, state):
        self.args, self.state, self.smoke = args, state, args.smoke
        self.wired = None  # interface towards the router, set by preflight
        self.router = Router(args.router)
        self.results_dir = QUAL / ('results-smoke' if args.smoke else 'results')
        self.results_file = self.results_dir / 'results.json'
        self.results = (json.loads(self.results_file.read_text())
                        if self.results_file.exists() and not args.rerun else {})
        if args.retry_failed:
            self.results = {k: v for k, v in self.results.items() if v['status'] not in ('FAIL', 'HUNG')}
        self.supersede(args.redo)
        self.ssid = state.setdefault('ssid', 'mtqual-' + secrets.token_hex(3))
        self.key = state.setdefault('key', secrets.token_hex(8))

    @property
    def host_ip(self):
        return wait_for('wired link to the router',
                        lambda: wired_route(self.router.address), 90)[1]

    def supersede(self, test_ids):
        """Forget named results so they run again, keeping the old records."""
        history = self.results_dir / 'superseded.json'
        old = json.loads(history.read_text()) if history.exists() else []
        known = set(self.results) | {record['test'] for record in old}
        unknown = [i for i in test_ids if i not in known]
        if unknown:
            raise SystemExit(f'no result to redo for: {", ".join(unknown)}')
        present = [i for i in test_ids if i in self.results]
        if present:
            old += [{'test': i, **self.results.pop(i)} for i in present]
            history.write_text(json.dumps(old, indent=1))

    def duration(self, full, smoke):
        return smoke if self.smoke else full

    def pending(self, ids):
        return [i for i in ids if i not in self.results or self.results[i]['status'] == 'ERROR']

    def record(self, test_id, status, data):
        self.results[test_id] = {'status': status, 'time': time.strftime('%F %T'), 'data': data}
        self.results_dir.mkdir(parents=True, exist_ok=True)
        self.results_file.write_text(json.dumps(self.results, indent=1))
        log(f'{status:7} {test_id}')

    def test(self, test_id, function, may_hang=False):
        """Run one test; a failure never stops the series."""
        if not self.pending([test_id]):
            return
        if may_hang:
            self.record(test_id, 'HUNG', {'note': 'the host did not come back from this test'})
            os.sync()
        directory = self.results_dir / test_id
        directory.mkdir(parents=True, exist_ok=True)
        log(f'start   {test_id}')
        since = time.time()
        try:
            ok, data = function(directory)
            status = ('INFO' if ok == 'INFO' else 'NOT RUN' if ok is None
                      else 'PASS' if ok else 'FAIL')
        except Fail as error:
            status, data = 'FAIL', {'error': str(error)}
        except Exception as error:  # harness problem, not a firmware result
            status, data = 'ERROR', {'error': repr(error)}
        except BaseException:  # stopped by the user, not hung
            if may_hang:
                del self.results[test_id]
                self.results_file.write_text(json.dumps(self.results, indent=1))
            raise
        text = kernel_log(since)
        (directory / 'kernel.log').write_text(text)
        data['kernel_errors'] = kernel_errors(text)
        # Reboot and suspend tests take the link down on purpose.
        if (status == 'FAIL' and self.wired
                and not re.search(r'\.reboot|\.suspend|^(pm|wow)\.', test_id)
                and f'{self.wired}: Link is Down' in text):
            status = 'ERROR'
            data['invalid'] = 'the wired link to the router dropped during this test'
        self.record(test_id, status, data)


def station_series(ctx, image):
    colds = [f'station.{image}.cold{n}' for n in range(1, 2 if ctx.smoke else 4)]
    names = ('recovery', 'soak') if ctx.smoke else ('recovery', 'soak', 'idle')
    suspends = ctx.args.suspend_tests and not ctx.smoke
    names += ('suspend',) if suspends else ()
    later = [f'station.{image}.{n}' for n in names]
    reboots = [f'station.{image}.reboot{n}' for n in range(1, 2 if ctx.smoke else 4)]
    kinds = () if ctx.smoke else ('wpa-tkip', 'wpa2-tkip', 'wep40', 'wep104')
    ciphers = [f'cipher.{image}.{c}' for c in kinds]
    if not ctx.pending(colds + later + reboots + ciphers):
        return
    load_module('intree', ctx.state)
    ctx.router.access_point(ctx.ssid, ctx.key)
    booted = {'name': None}

    def make_station(directory):
        return Station(booted['name'], ctx.ssid, ctx.key, ctx.host_ip, directory)

    for test_id in ctx.pending(colds):
        def cold(directory, test_id=test_id):
            booted['name'] = cold_start(image)
            station = make_station(directory)
            station.start()
            return test_cold(ctx, station)
        ctx.test(test_id, cold)
    if booted['name'] is None:
        try:
            booted['name'] = cold_start(image)
        except Fail as error:
            for test_id in ctx.pending(later + reboots + ciphers):
                ctx.record(test_id, 'ERROR', {'error': f'no cold start: {error}'})
            return

    suspend_id = f'station.{image}.suspend'
    if suspends and ctx.pending([suspend_id]):
        # Before the long tests, so that a suspend failure shows early.
        ctx.router.access_point(ctx.ssid, ctx.key)
        ctx.test(suspend_id, lambda d: test_suspend(ctx, nm_connect(ctx, booted['name'])),
                 may_hang=True)
        run(['nmcli', 'connection', 'delete', NM_PROFILE], check=False)
        if ctx.results.get(suspend_id, {}).get('status') != 'PASS':
            log(f'stopping {image} station tests: suspend did not pass')
            return

    def connected(function):
        def inner(directory):
            ctx.router.access_point(ctx.ssid, ctx.key)
            netns_destroy()
            booted['name'] = wait_interface()
            station = make_station(directory)
            station.start()
            return function(ctx, station)
        return inner

    for suffix, function in (('recovery', test_recovery), ('soak', test_soak),
                             ('idle', test_idle)):
        if not (ctx.smoke and suffix == 'idle'):
            ctx.test(f'station.{image}.{suffix}', connected(function))

    for test_id, cipher in zip(ciphers, kinds):
        def run_cipher(directory, cipher=cipher):
            netns_destroy()
            return test_cipher(ctx, wait_interface(), directory, cipher)
        ctx.test(test_id, run_cipher)

    if ctx.pending(reboots):
        ctx.router.access_point(ctx.ssid, ctx.key)
        for number, test_id in enumerate(reboots, 1):
            # The last reboot also moves the AP to another channel.
            channel = 11 if number == len(reboots) else 6
            ctx.test(test_id, lambda d, c=channel: test_router_reboot(
                ctx, nm_connect(ctx, booted['name']), c))
        run(['nmcli', 'connection', 'delete', NM_PROFILE], check=False)


def patched_series(ctx, image):
    wow = ([f'wow.{image}.magic', f'wow.{image}.rekey']
           if ctx.args.suspend_tests and image != 'imilab' and not ctx.smoke else [])
    aps = [f'ap.repo.{image}']
    upstream = f'ap.upstream.{image}'
    if not ctx.smoke:
        if ctx.args.upstream_ko:
            if ctx.results.get(upstream, {}).get('status') == 'NOT RUN':
                del ctx.results[upstream]
            aps.append(upstream)
        elif ctx.pending([upstream]):
            ctx.record(upstream, 'NOT RUN', {'not_run': 'no --upstream-ko given'})
    todo = ctx.pending(wow + aps)
    if not todo:
        return
    load_module('repo', ctx.state)
    try:
        cold_start(image)
    except Fail as error:
        for test_id in todo:
            ctx.record(test_id, 'ERROR', {'error': f'no cold start: {error}'})
        return

    def current():
        netns_destroy()
        return wait_interface()

    def upstream_ap(directory):
        # The firmware stays loaded in the adapter; only the driver changes.
        load_module('upstream', ctx.state, ctx.args.upstream_ko)
        return test_ap(ctx, current(), directory)

    if f'wow.{image}.magic' in todo:
        ctx.test(f'wow.{image}.magic', lambda d: test_wow(ctx, current(), d, rekey=False),
                 may_hang=True)
    if f'wow.{image}.rekey' in todo:
        ctx.test(f'wow.{image}.rekey', lambda d: test_wow(ctx, current(), d, rekey=True),
                 may_hang=True)
    if f'ap.repo.{image}' in todo:
        ctx.test(f'ap.repo.{image}', lambda d: test_ap(ctx, current(), d))
    if upstream in todo:
        ctx.test(upstream, upstream_ap)


def keys_series(ctx, image):
    kinds = ('ccmp',) if ctx.smoke else ('ccmp', 'wpa-tkip', 'wpa2-tkip', 'wep40', 'wep104')
    todo = ctx.pending([f'keys.{image}.{k}' for k in kinds])
    if not todo:
        return
    if not Path('/sys/module/usbmon').exists():
        ctx.state['usbmon_loaded'] = True
        ctx.state.save()
        run(['modprobe', 'usbmon'])
        run(['udevadm', 'settle'], check=False)
    load_module('intree', ctx.state)
    ctx.router.access_point(ctx.ssid, ctx.key)
    try:
        cold_start(image)
    except Fail as error:
        for test_id in todo:
            ctx.record(test_id, 'ERROR', {'error': f'no cold start: {error}'})
        return
    for test_id in todo:
        def run_keys(directory, security=test_id.rsplit('.', 1)[1]):
            netns_destroy()
            return test_keys(ctx, wait_interface(), directory, security)
        ctx.test(test_id, run_keys)


def usb_suspend_series(ctx, image):
    test_id = f'usbsuspend.{image}'
    if not ctx.pending([test_id]):
        return
    load_module('intree', ctx.state)
    ctx.router.access_point(ctx.ssid, ctx.key)
    try:
        name = cold_start(image)
    except Fail as error:
        ctx.record(test_id, 'ERROR', {'error': f'no cold start: {error}'})
        return
    ctx.test(test_id, lambda directory: test_usb_suspend(ctx, name, directory))


def pm_series(ctx, image):
    test_id = f'pm.{image}'
    if not ctx.pending([test_id]):
        return
    load_module('intree', ctx.state)
    ctx.router.access_point(ctx.ssid, ctx.key)
    try:
        name = cold_start(image)
    except Fail as error:
        ctx.record(test_id, 'ERROR', {'error': f'no cold start: {error}'})
        return
    ctx.test(test_id, lambda directory: test_pm(ctx, name, directory), may_hang=True)
    run(['nmcli', 'connection', 'delete', NM_PROFILE], check=False)


def summary(ctx):
    lines = ['| Test | Result |', '| --- | --- |']
    lines += [f'| {key} | {value["status"]} |' for key, value in sorted(ctx.results.items())]
    ctx.results_dir.mkdir(parents=True, exist_ok=True)
    (ctx.results_dir / 'summary.md').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))


# --------------------------------------------------------- setup / restore

def wired_route(router):
    """(interface, source address) if the router is reached without Wi-Fi."""
    out = run(['ip', '-4', '-o', 'route', 'get', router], check=False).stdout
    match = re.search(r'dev (\S+) src ([\d.]+)', out)
    if not match or Path(f'/sys/class/net/{match.group(1)}/phy80211').exists():
        return None
    return match.group(1), match.group(2)


def await_router(router, timeout=90):
    """Wait for a cable just plugged in or a router still booting."""
    address = router.address
    if not wired_route(address) or not router.alive():
        log(f'waiting up to {timeout} s for {address} on the wired port...')
    try:
        wired = wait_for('wired route', lambda: wired_route(address), timeout, 2)
    except Fail:
        raise SystemExit(f'no wired path to {address}: is the router powered, the cable '
                         'plugged in, and does the wired port have an address in its subnet? '
                         'See: ip -br addr')
    try:
        wait_for('SSH', router.alive, timeout, 3)
    except Fail:
        raise SystemExit(f'{address} is on {wired[0]} but SSH to root@{address} fails')
    return wired


def head_commit():
    head = (ROOT / '.git' / 'HEAD').read_text().strip()
    if not head.startswith('ref: '):
        return head
    ref = ROOT / '.git' / head[5:]
    return ref.read_text().strip() if ref.exists() else head


def source_hash():
    """Identifies the firmware sources, also when they are not committed."""
    digest = hashlib.sha256()
    for path in sorted([*ROOT.glob('src/*'), *ROOT.glob('include/*'),
                        ROOT / 'station.ld', ROOT / 'Makefile']):
        digest.update(path.name.encode() + b'\0' + path.read_bytes())
    return digest.hexdigest()


def build_is_stale(images):
    """Whether make would rebuild any of these images."""
    built = [str(IMAGES[i].relative_to(ROOT)) for i in images if i in ('quiet', 'verbose')]
    return bool(built) and run(['make', '-q', '-C', str(ROOT), *built], check=False).returncode != 0


def preflight(ctx):
    for tool in ('iw', 'ip', 'wpa_supplicant', 'wpa_cli', 'busybox', 'iperf3', 'hostapd',
                 'dnsmasq', 'rtcwake', 'systemctl', 'ssh', 'nmcli', 'journalctl'):
        if not shutil.which(tool):
            raise SystemExit(f'missing host tool: {tool}')
    for image in ctx.args.images:
        if not IMAGES[image].is_file():
            raise SystemExit(f'missing image: {IMAGES[image]}; if it is target_firmware, run: '
                             'make all verbose')
    if build_is_stale(ctx.args.images):
        raise SystemExit('the firmware is older than its sources; run (without sudo): '
                         'make all verbose')
    for image in ctx.args.images:
        data = IMAGES[image].read_bytes()
        log(f'{image}: {IMAGES[image]}, built {data[16:28].decode("ascii", "replace")} UTC, '
            f'SHA-256 {hashlib.sha256(data).hexdigest()[:8]}')
    if not REPO_KO.is_file():
        raise SystemExit(f'missing module: {REPO_KO}')
    if not usb_device():
        raise SystemExit('MT7601U adapter is not plugged in')
    wired = await_router(ctx.router)
    for label, check in (('etherwake', 'which etherwake'), ('iperf3', 'which iperf3'),
                         ('wireless.radio0', 'uci -q get wireless.radio0'),
                         ('wireless.default_radio0', 'uci -q get wireless.default_radio0'),
                         ('network.wwan', 'uci -q get network.wwan')):
        if ctx.router.sh(check, check=False).returncode:
            raise SystemExit(f'router is missing {label}')
    release = ctx.router.sh('. /etc/openwrt_release; echo $DISTRIB_DESCRIPTION; '
                            'cat /tmp/sysinfo/model').stdout.split('\n')
    facts = {'host_kernel': os.uname().release, 'router': release[:2],
             'commit': head_commit(), 'source_sha256': source_hash(),
             'images': {i: {'sha256': sha256(IMAGES[i]), 'bytes': IMAGES[i].stat().st_size}
                        for i in ctx.args.images},
             'repo_module_sha256': sha256(REPO_KO)}
    if ctx.args.upstream_ko:
        facts['upstream_module_sha256'] = sha256(ctx.args.upstream_ko)
    ctx.results_dir.mkdir(parents=True, exist_ok=True)
    record = ctx.results_dir / 'environment.json'
    if record.exists() and not ctx.args.rerun:
        earlier = json.loads(record.read_text())
        # Results are only comparable if each image is still the one tested before.
        for image, info in earlier.get('images', {}).items():
            if facts['images'].setdefault(image, info) != info:
                raise SystemExit(f'{image} changed since the earlier results; use --rerun')
    record.write_text(json.dumps(facts, indent=1))
    ctx.wired = wired[0]
    log(f'router: {" / ".join(release[:2])}; wired peer {wired[1]} on {wired[0]}')


def prepare(ctx):
    state = ctx.state
    state['router'] = ctx.router.address
    if 'firmware' not in state:
        backup = QUAL / 'original-override.bin'
        if FIRMWARE.exists():
            shutil.copyfile(FIRMWARE, backup)
            state['firmware'] = str(backup)
        else:
            state['firmware'] = None
    sysctls = state.setdefault('sysctls', {})
    # Two interfaces share the router subnet: stop ARP replies from the wrong one.
    for name, value in (('arp_ignore', '1'), ('arp_announce', '2')):
        node = Path(f'/proc/sys/net/ipv4/conf/all/{name}')
        sysctls.setdefault(str(node), node.read_text().strip())
        state.save()
        node.write_text(value)
    # Keep other saved Wi-Fi networks from capturing the adapter while the test AP is down.
    active = run(['nmcli', '-t', '-f', 'UUID', 'connection', 'show', '--active']).stdout.split()
    paused = state.setdefault('autoconnect', [])
    listing = run(['nmcli', '-t', '-f', 'UUID,TYPE,AUTOCONNECT', 'connection', 'show']).stdout
    for line in listing.splitlines():
        uuid, kind, auto = line.split(':')
        if kind == '802-11-wireless' and auto == 'yes' and uuid not in active:
            paused.append(uuid)
    # The adapter's own profile is active now and must be paused too.
    own = run(['nmcli', '-g', 'GENERAL.CON-UUID', 'device', 'show', interface() or ''],
              check=False)
    if own.stdout.strip() and own.stdout.strip() not in paused:
        paused.append(own.stdout.strip())
    state.save()
    for uuid in paused:
        run(['nmcli', 'connection', 'modify', '--temporary', 'uuid', uuid,
             'connection.autoconnect', 'no'], check=False)
    ctx.router.backup()
    state['router_changed'] = True
    state.save()


def restore(state, router_address):
    log('restoring host and router')
    problems = []

    def step(label, function):
        try:
            function()
        except Exception as error:
            problems.append(f'{label}: {error}')

    step('namespace', netns_destroy)
    step('NetworkManager profile', lambda: run(
        ['nmcli', 'connection', 'delete', NM_PROFILE], check=False))
    if state.get('firmware'):
        step('firmware', lambda: shutil.copyfile(state['firmware'], FIRMWARE))
    elif 'firmware' in state:
        step('firmware', lambda: FIRMWARE.unlink(missing_ok=True))
    if state.get('module_changed'):
        step('driver', lambda: (run(['rmmod', 'mt7601u'], check=False),
                                run(['modprobe', 'mt7601u'])))
    for node, value in state.get('sysctls', {}).items():
        step(node, lambda: Path(node).write_text(value))
    for node in state.get('wakeup', []):
        if Path(node).exists():
            step(node, lambda: Path(node).write_text('disabled'))
    for uuid in state.get('autoconnect', []):
        step('autoconnect', lambda: run(['nmcli', 'connection', 'modify', '--temporary', 'uuid',
                                         uuid, 'connection.autoconnect', 'yes'], check=False))
    step('NetworkManager', lambda: (NM_CONF.unlink(missing_ok=True),
                                    run(['nmcli', 'general', 'reload'])))
    if state.get('router_changed'):
        def router():
            device = Router(state.get('router', router_address))
            wait_for('router SSH', device.alive, 150, 3)
            device.restore()
        step('router', router)
    if 'pm_test' in state:
        step('pm_test', lambda: (PM_TEST.write_text('none'),
                                 PM_DELAY.write_text(state['pm_test'])))
    if state.get('usbmon_loaded'):
        step('usbmon', lambda: run(['modprobe', '-r', 'usbmon'], check=False))
    shutil.rmtree(RUN, ignore_errors=True)
    if problems:
        print('RESTORE INCOMPLETE, fix and rerun with --restore:\n  ' + '\n  '.join(problems))
        notify('Test run ended: RESTORE INCOMPLETE', 'See the terminal.', urgent=True, keep=True)
        return False
    STATE_FILE.unlink(missing_ok=True)
    print('\a>>> Restored. Replug the adapter once to load your original firmware.')
    notify('Test run ended, settings restored',
           'Replug the adapter once to load your original firmware.', keep=True)
    return True


def give_back_ownership():
    uid, gid = os.environ.get('SUDO_UID'), os.environ.get('SUDO_GID')
    if uid:
        run(['chown', '-R', f'{uid}:{gid}', str(QUAL)], check=False)


def plan(args):
    print(f"""Dry run: nothing is executed or contacted.

Temporary changes: {FIRMWARE} (backed up), mt7601u module, netns '{NS}',
{NM_CONF}, in-memory NetworkManager autoconnect flags, all.arp_ignore/arp_announce,
USB wakeup flags, and on root@{args.router}: {ROUTER_FILES} in /etc/config
(backed up to {ROUTER_BACKUP}; radio switched between AP and client; reboots).

Images: {', '.join(args.images)}""")
    if args.smoke:
        print('  smoke: 1 cold start, recovery, 150 s soak, 1 router reboot (1 replug), then '
              'a 60 s AP test with the repo patch (1 replug)')
        return
    for image in args.images:
        if 'station' in args.only:
            extra = ', 3 suspends' if args.suspend_tests else ''
            print(f'  [{image}] in-tree driver: 3 cold starts (3 replugs), recovery, 15 min soak '
                  f'with rekey, 10 min idle, TKIP/WEP, 3 router reboots{extra}')
        if 'usbsuspend' in args.only:
            print(f'  [{image}] suspend only the adapter USB port, {args.cycles} time(s) '
                  '(1 replug); the computer stays awake')
        if 'pm' in args.only:
            print(f'  [{image}] suspend and resume all devices without sleeping (1 replug)')
        if 'keys' in args.only:
            print(f'  [{image}] hardware-key evidence (1 replug): CCMP across group renewals, '
                  'TKIP, WEP; USB capture in memory')
        if 'patched' in args.only:
            wow = ('Wake on WLAN (suspends this host), '
                   if args.suspend_tests and image != 'imilab' else '')
            print(f'  [{image}] patched driver (1 replug): {wow}AP mode, repo and upstream patch')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--router', default='192.168.2.1')
    parser.add_argument('--images', nargs='+', choices=IMAGES, default=CANDIDATES)
    parser.add_argument('--only', nargs='+',
                        choices=('station', 'keys', 'patched', 'usbsuspend', 'pm'),
                        default=['station', 'keys', 'patched'])
    parser.add_argument('--upstream-ko', type=Path, help='module built from the upstream series')
    parser.add_argument('--smoke', action='store_true', help='short run of one image')
    parser.add_argument('--rerun', action='store_true', help='ignore earlier results')
    parser.add_argument('--retry-failed', action='store_true', help='repeat FAIL and HUNG results')
    parser.add_argument('--suspend-tests', action='store_true',
                        help='also run the suspend and Wake on WLAN tests; they suspend this '
                             'computer and one such run locked it up')
    parser.add_argument('--redo', nargs='+', default=[], metavar='TEST',
                        help='run these tests again, for example after a power cut')
    parser.add_argument('--cycles', type=int, default=1,
                        help='port suspends per image in the usbsuspend test')
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--test-notification', action='store_true',
                        help='send one desktop notification and exit')
    parser.add_argument('--restore', action='store_true')
    args = parser.parse_args()
    if args.smoke and args.images == CANDIDATES:
        args.images = ['verbose']
    if args.upstream_ko:
        args.upstream_ko = args.upstream_ko.resolve()
    if args.dry_run:
        return plan(args)
    if args.test_notification:
        sent = notify('MT7601U test notification', 'Prompts and warnings will look like this.')
        print('sent' if sent else 'could not send a desktop notification')
        return None if sent else 1
    if os.geteuid():
        raise SystemExit('run with sudo (or use --dry-run)')
    os.umask(0o022)
    state = State().load()
    if args.restore:
        ok = restore(state, args.router)
        give_back_ownership()
        return None if ok else 1
    if 'firmware' in state:
        raise SystemExit('an earlier run was not restored: run with --restore first')

    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, lambda *_: sys.exit(1))
    ctx = Context(args, state)
    preflight(ctx)
    try:
        prepare(ctx)
        for image in args.images:
            if 'usbsuspend' in args.only:
                usb_suspend_series(ctx, image)
            if 'pm' in args.only:
                pm_series(ctx, image)
        for image in args.images:
            if 'station' in args.only:
                station_series(ctx, image)
        for image in args.images:
            if 'keys' in args.only:
                keys_series(ctx, image)
        for image in args.images:
            if 'patched' in args.only:
                patched_series(ctx, image)
    finally:
        summary(ctx)
        restore(state, args.router)
        give_back_ownership()
    return None


if __name__ == '__main__':
    sys.exit(main())
