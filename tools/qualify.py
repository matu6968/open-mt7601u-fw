#!/usr/bin/env python3
"""Hardware qualification of MT7601U firmware against a wired OpenWrt test router.

Run as root. The adapter under test, the router (over Ethernet) and this host are
changed temporarily; `--restore` undoes everything, also after a crashed run.
"""
import argparse
import contextlib
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import shutil
import signal
import socket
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

IMAGES = {
    'quiet': QUAL / 'out' / 'mt7601u.bin',
    'verbose': QUAL / 'out' / 'mt7601u-verbose.bin',
    'imilab': ROOT.parent.parent / 'blobs' / 'imilab-7601ufw.bin',
}
REPO_KO = QUAL / 'linux-ap' / 'mt7601u.ko'


class Fail(Exception):
    """A test step did not meet its requirement."""


def log(message):
    print(f'[{time.strftime("%H:%M:%S")}] {message}', flush=True)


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

    def _wireless(self, channel, options):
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
    wait_for(f'a cold load of build {stamp}',
             lambda: f'Build time: {stamp}' in kernel_log(since), 7 * 86400)
    name = wait_interface()
    return name


def usb_reset():
    device = usb_device()
    node = '/dev/bus/usb/%03d/%03d' % (int((device / 'busnum').read_text()),
                                       int((device / 'devnum').read_text()))
    with open(node, 'wb') as handle:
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
    before = suspended_seconds()
    run(['rtcwake', '-m', 'freeze', '-s', str(seconds)], timeout=seconds + 90)
    time.sleep(1)
    return round(suspended_seconds() - before, 1)


def test_suspend(ctx, name):
    cycles = []
    for _ in range(1 if ctx.smoke else 3):
        wait_for('ping before suspend', lambda: nm_link(name, ctx)['ping'], 60)
        slept = freeze(30)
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
            slept = freeze(alarm)
            time.sleep(8)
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
        self.router = Router(args.router)
        self.results_dir = QUAL / ('results-smoke' if args.smoke else 'results')
        self.results_file = self.results_dir / 'results.json'
        self.results = (json.loads(self.results_file.read_text())
                        if self.results_file.exists() and not args.rerun else {})
        if args.retry_failed:
            self.results = {k: v for k, v in self.results.items() if v['status'] != 'FAIL'}
        self.ssid = state.setdefault('ssid', 'mtqual-' + secrets.token_hex(3))
        self.key = state.setdefault('key', secrets.token_hex(8))

    @property
    def host_ip(self):
        return wait_for('wired link to the router',
                        lambda: wired_route(self.router.address), 90)[1]

    def duration(self, full, smoke):
        return smoke if self.smoke else full

    def pending(self, ids):
        return [i for i in ids if i not in self.results or self.results[i]['status'] == 'ERROR']

    def record(self, test_id, status, data):
        self.results[test_id] = {'status': status, 'time': time.strftime('%F %T'), 'data': data}
        self.results_dir.mkdir(parents=True, exist_ok=True)
        self.results_file.write_text(json.dumps(self.results, indent=1))
        log(f'{status:7} {test_id}')

    def test(self, test_id, function):
        """Run one test; a failure never stops the series."""
        if not self.pending([test_id]):
            return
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
        text = kernel_log(since)
        (directory / 'kernel.log').write_text(text)
        data['kernel_errors'] = kernel_errors(text)
        self.record(test_id, status, data)


def station_series(ctx, image):
    colds = [f'station.{image}.cold{n}' for n in range(1, 2 if ctx.smoke else 4)]
    names = ('recovery', 'soak') if ctx.smoke else ('recovery', 'soak', 'idle', 'suspend')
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

    suspend_id = f'station.{image}.suspend'
    if ctx.pending(reboots + ([] if ctx.smoke else [suspend_id])):
        ctx.router.access_point(ctx.ssid, ctx.key)
        for number, test_id in enumerate(reboots, 1):
            # The last reboot also moves the AP to another channel.
            channel = 11 if number == len(reboots) else 6
            ctx.test(test_id, lambda d, c=channel: test_router_reboot(
                ctx, nm_connect(ctx, booted['name']), c))
        if not ctx.smoke:
            ctx.router.access_point(ctx.ssid, ctx.key)
            ctx.test(suspend_id, lambda d: test_suspend(ctx, nm_connect(ctx, booted['name'])))
        run(['nmcli', 'connection', 'delete', NM_PROFILE], check=False)


def patched_series(ctx, image):
    wow = [] if image == 'imilab' or ctx.smoke else [f'wow.{image}.magic', f'wow.{image}.rekey']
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
        ctx.test(f'wow.{image}.magic', lambda d: test_wow(ctx, current(), d, rekey=False))
    if f'wow.{image}.rekey' in todo:
        ctx.test(f'wow.{image}.rekey', lambda d: test_wow(ctx, current(), d, rekey=True))
    if f'ap.repo.{image}' in todo:
        ctx.test(f'ap.repo.{image}', lambda d: test_ap(ctx, current(), d))
    if upstream in todo:
        ctx.test(upstream, upstream_ap)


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


def preflight(ctx):
    for tool in ('iw', 'ip', 'wpa_supplicant', 'wpa_cli', 'busybox', 'iperf3', 'hostapd',
                 'dnsmasq', 'rtcwake', 'ssh', 'nmcli', 'journalctl'):
        if not shutil.which(tool):
            raise SystemExit(f'missing host tool: {tool}')
    for image in ctx.args.images:
        if not IMAGES[image].is_file():
            raise SystemExit(f'missing image: {IMAGES[image]}')
    if not REPO_KO.is_file():
        raise SystemExit(f'missing module: {REPO_KO}')
    if not usb_device():
        raise SystemExit('MT7601U adapter is not plugged in')
    wired = wired_route(ctx.router.address)
    if not wired:
        raise SystemExit(f'{ctx.router.address} must be reached over Ethernet')
    if not ctx.router.alive():
        raise SystemExit(f'cannot SSH to root@{ctx.router.address}')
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
    (ctx.results_dir / 'environment.json').write_text(json.dumps(facts, indent=1))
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
    shutil.rmtree(RUN, ignore_errors=True)
    if problems:
        print('RESTORE INCOMPLETE, fix and rerun with --restore:\n  ' + '\n  '.join(problems))
        return False
    STATE_FILE.unlink(missing_ok=True)
    print('\a>>> Restored. Replug the adapter once to load your original firmware.')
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
            print(f'  [{image}] in-tree driver: 3 cold starts (3 replugs), recovery, 15 min soak '
                  'with rekey, 10 min idle, TKIP/WEP, 3 router reboots, 3 suspends')
        if 'patched' in args.only:
            wow = '' if image == 'imilab' else 'Wake on WLAN (suspends this host), '
            print(f'  [{image}] patched driver (1 replug): {wow}AP mode, repo and upstream patch')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--router', default='192.168.2.1')
    parser.add_argument('--images', nargs='+', choices=IMAGES, default=list(IMAGES))
    parser.add_argument('--only', nargs='+', choices=('station', 'patched'),
                        default=['station', 'patched'])
    parser.add_argument('--upstream-ko', type=Path, help='module built from the upstream series')
    parser.add_argument('--smoke', action='store_true', help='short run of one image')
    parser.add_argument('--rerun', action='store_true', help='ignore earlier results')
    parser.add_argument('--retry-failed', action='store_true', help='repeat FAIL results')
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--restore', action='store_true')
    args = parser.parse_args()
    if args.smoke and args.images == list(IMAGES):
        args.images = ['verbose']
    if args.upstream_ko:
        args.upstream_ko = args.upstream_ko.resolve()
    if args.dry_run:
        return plan(args)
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
            if 'station' in args.only:
                station_series(ctx, image)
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
