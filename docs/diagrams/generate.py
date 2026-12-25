#!/usr/bin/env python3
"""Generates docs/diagrams/{linux,windows}-virtual-monitors.svg, network-traffic.svg and network-bandwidth.svg:
python3 docs/diagrams/generate.py docs/diagrams (then rsvg-convert -w 1640 X.svg -o X.png for the PNGs)."""
import sys
from xml.sax.saxutils import escape

LILAC, LILAC_DARK, LILAC_LIGHT = '#A47DAB', '#75557d', '#efe6f1'
INK, DIM = '#28252a', '#5f5862'
ZONE = {'user': '#f6f3ee', 'kernel': '#eef0f6', 'hw': '#f1f5ee', 'remote': '#f8eef0', 'net': '#f3f3f5'}
# Traffic kinds (network diagrams)
VIDEO, AUDIO, CAM, USB, CTRL = LILAC, '#4f86b5', '#d08a32', '#5c9c5c', '#8d868c'


class Svg:
    def __init__(self, w, h, title, subtitle):
        self.w, self.h, self.parts = w, h, []
        self.add(f'<rect width="{w}" height="{h}" fill="#ffffff"/>')
        self.text(30, 44, title, 26, weight='bold')
        self.text(30, 70, subtitle, 14, fill=DIM)

    def add(self, s):
        self.parts.append(s)

    def text(self, x, y, s, size=13, fill=INK, weight='normal', anchor='start', italic=False):
        style = ' font-style="italic"' if italic else ''
        self.add(f'<text x="{x}" y="{y}" font-size="{size}" fill="{fill}" font-weight="{weight}" '
                 f'text-anchor="{anchor}" xml:space="preserve"{style}>{escape(s)}</text>')

    def zone(self, x, y, w, h, name, kind):
        self.add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="{ZONE[kind]}" stroke="#d9d4cc"/>')
        self.text(x + 12, y + 22, name, 13, fill=DIM, weight='bold')

    def box(self, x, y, w, h, title, lines=(), accent=False, small=False, fill='#ffffff'):
        stroke = LILAC_DARK if accent else '#9a9298'
        self.add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="7" fill="{fill}" stroke="{stroke}" '
                 f'stroke-width="{2 if accent else 1.2}"/>')
        if accent:
            self.add(f'<rect x="{x}" y="{y}" width="{w}" height="28" rx="7" fill="{LILAC}"/>'
                     f'<rect x="{x}" y="{y + 20}" width="{w}" height="8" fill="{LILAC}"/>')
            self.text(x + 10, y + 19, title, 14, fill='#ffffff', weight='bold')
            ty = y + 46
        else:
            self.text(x + 10, y + (18 if small else 21), title, 12 if small else 14, weight='bold')
            ty = y + (34 if small else 40)
        for line in lines:
            if line.startswith('*'):
                self.text(x + 10, ty, line[1:], 12, fill=LILAC_DARK, weight='bold')
            elif line.startswith('~'):
                self.text(x + 10, ty, line[1:], 11.5, fill=DIM, italic=True)
            else:
                self.text(x + 10, ty, line, 12.5)
            ty += 17 if not small else 15

    def arrow(self, pts, label='', lx=None, ly=None, color=INK, dashed=False, width=1.6, anchor='middle', step=None):
        d = 'M' + ' L'.join(f'{x},{y}' for x, y in pts)
        dash = ' stroke-dasharray="6 4"' if dashed else ''
        mid = 'arrow-l' if color == LILAC_DARK else 'arrow'
        self.add(f'<path d="{d}" fill="none" stroke="{color}" stroke-width="{width}"{dash} marker-end="url(#{mid})"/>')
        if label:
            if lx is None:
                (x1, y1), (x2, y2) = pts[-2], pts[-1]
                lx, ly = (x1 + x2) / 2, (y1 + y2) / 2 - 6
            for i, part in enumerate(label.split('\n')):
                self.text(lx, ly + i * 15, part, 12, fill=color, anchor=anchor)
        if step is not None:
            (sx, sy) = step
            self.badge(sx, sy, pts and None)

    def badge(self, x, y, n):
        self.add(f'<circle cx="{x}" cy="{y}" r="11" fill="{LILAC_DARK}"/>')
        self.text(x, y + 4.5, str(n), 12, fill='#ffffff', weight='bold', anchor='middle')

    def legend(self, x, y, items):
        for i, (n, s) in enumerate(items):
            self.badge(x + 11, y + i * 22, n)
            self.text(x + 30, y + 4 + i * 22, s, 12.5)

    def save(self, path):
        head = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" height="{self.h}" '
                f'viewBox="0 0 {self.w} {self.h}" font-family="DejaVu Sans, Verdana, sans-serif">'
                '<defs>'
                f'<marker id="arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="8" markerHeight="8" orient="auto-start-reverse"><path d="M0,0 L10,5 L0,10 z" fill="{INK}"/></marker>'
                f'<marker id="arrow-l" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="8" markerHeight="8" orient="auto-start-reverse"><path d="M0,0 L10,5 L0,10 z" fill="{LILAC_DARK}"/></marker>'
                '</defs>')
        with open(path, 'w') as f:
            f.write(head + '\n'.join(self.parts) + '</svg>\n')


def linux(path):
    s = Svg(1640, 1060, 'Linux host: how the virtual monitors work (farpoint-drm)',
            'Tested with KDE Plasma on Wayland and an AMD Radeon GPU. The desktop thinks it has two real monitors; '
            'farpoint-drm hands each finished frame to farpoint-host, which streams it to Farstation.')
    s.zone(20, 90, 1290, 360, 'USER SPACE', 'user')
    s.zone(20, 465, 1290, 345, 'KERNEL', 'kernel')
    s.zone(20, 825, 1290, 220, 'HARDWARE', 'hw')
    s.zone(1330, 90, 290, 955, 'FARSTATION (office)', 'remote')

    s.box(45, 130, 190, 110, 'Apps and games', ['draw their windows', '(Wayland clients)'])
    s.box(270, 120, 400, 310, 'KWin (Wayland compositor)', [
        'Sees two ordinary monitors, Virtual-1 and',
        'Virtual-2, named and sized like Farstation\'s',
        'own monitors (e.g. AW2725DM, 2560×1440',
        '@ 59.951 Hz), so it restores their layout',
        'and window positions.',
        '',
        'Composes the desktop on the GPU (through',
        'amdgpu), copies each frame into a farpoint',
        'buffer (a linear "dumb" buffer in system',
        'memory) and page-flips it onto the virtual',
        'output, then waits for vblank: exactly as',
        'with a real monitor.'])
    s.box(700, 120, 590, 310, 'farpoint-host (systemd service, root)', [
        '*Frame path',
        'poll() on /dev/farpoint-ctl, then GET_FRAME: a dma-buf fd of the frame',
        'import it into VA-API (cached: the same buffers come back every few frames)',
        'GPU video processor converts RGB → NV12, VCN encodes H.264',
        'RELEASE the frame; encrypt (AES-GCM); send over UDP',
        '*Control',
        'SET_CONNECTED: plug a virtual monitor in or out (hotplug)',
        'SET_IDENTITY + SET_MODE: the client monitor\'s EDID name and mode',
        'ADJUST_PHASE: phase lock, from Farstation\'s timing reports',
        '~farpoint-monitors.service connects the monitors at boot; they stay',
        '~between sessions in the last layout, until a real monitor is plugged in.'], accent=True)

    s.box(45, 505, 950, 285, 'farpoint-drm  (kernel module; a "faux" DRM device: /dev/dri/card1)', [], accent=True)
    for i, x in enumerate((60, 365)):
        s.box(x, 548, 290, 225, f'Output {i}  (Virtual-{i + 1})', [
            'connector: EDID identity',
            '  (the client monitor\'s)',
            'CRTC + primary plane:',
            '  KWin\'s page flips land here',
            'vblank timer: an hrtimer at',
            '  the client monitor\'s refresh,',
            '  moved by ADJUST_PHASE',
            '  (≤ 0.5 ms per frame)',
            'frame slot: the newest commit;',
            '  an older undelivered one is',
            '  replaced: KWin never waits'], small=True, fill=LILAC_LIGHT)
    s.box(670, 548, 310, 225, '/dev/farpoint-ctl  (ioctls)', [
        'INFO           outputs, counters',
        'SET_CONNECTED  hotplug',
        'SET_MODE /',
        '  SET_TIMING   the mode',
        'SET_IDENTITY   EDID name, serial',
        'GET_FRAME      dma-buf fd',
        'RELEASE        buffer back',
        'ADJUST_PHASE   move the vblank',
        '~when the host opens it, each',
        '~output\'s current frame is offered'], small=True)
    s.box(1025, 505, 265, 285, 'amdgpu (card0)', [
        'driver of the real GPU:',
        'rendering for KWin,',
        'VA-API (video processor,',
        'encoder) for the host',
        '',
        'Real monitor outputs',
        '(DP, HDMI): nothing',
        'connected (headless)'])

    s.box(45, 865, 960, 160, 'AMD Radeon GPU (can be the only GPU)', [])
    for x, t, l in ((65, '3D engine', ['KWin composes', 'the desktop']), (380, 'Video processor', ['RGB → NV12', '(host, VA-API)']),
                    (695, 'VCN encoder', ['H.264 (host,', 'h264_vaapi)'])):
        s.box(x, 900, 290, 105, t, l, small=True)
    s.box(1035, 885, 255, 125, 'Ethernet (1 Gb/s)', ['to the office switch', '~video, audio, USB, input'])

    s.box(1350, 130, 250, 280, 'farpoint-client', [
        'receives the stream,',
        'decodes (VA-API) and',
        'page-flips each frame',
        'onto the real monitor',
        'just before its refresh',
        '',
        'reports how early or',
        'late frames arrive',
        '(PHASE) every second'], accent=True)
    s.box(1350, 440, 250, 110, 'Real monitors', ['the monitors on', 'Farstation\'s desk'])
    s.box(1350, 580, 250, 160, 'Back to the host', ['keyboard and mouse', 'microphone, webcam', 'remote USB devices', '~(into uinput, PipeWire,', '~v4l2loopback, USB/IP)'])

    s.arrow([(235, 185), (268, 185)], '')
    s.arrow([(330, 432), (330, 546)], 'atomic commit\n(farpoint buffer)', 342, 470, anchor='start', color=LILAC_DARK, width=2.4)
    s.badge(318, 455, 1)
    s.arrow([(600, 546), (600, 432)], 'vblank /\nflip done', 588, 470, anchor='end', dashed=True)
    s.arrow([(760, 432), (760, 546)], 'ioctls', 772, 492, anchor='start', dashed=True)
    s.arrow([(900, 546), (900, 432)], 'GET_FRAME →\ndma-buf fd', 888, 470, anchor='end', color=LILAC_DARK, width=2.4)
    s.badge(912, 455, 2)
    s.arrow([(1150, 432), (1150, 503)], 'VA-API', 1162, 472, anchor='start', color=LILAC_DARK, width=2.4)
    s.badge(1138, 455, 3)
    s.arrow([(1060, 792), (1060, 845), (840, 845), (840, 898)], 'convert + encode', 1072, 832, anchor='start', color=LILAC_DARK, width=2.4)
    s.arrow([(1290, 300), (1316, 300), (1316, 870), (1200, 870), (1200, 883)], '', color=LILAC_DARK, width=2.4)
    s.arrow([(1290, 960), (1348, 960), (1348, 412)], 'UDP\nH.264', 1354, 990, anchor='start', color=LILAC_DARK, width=2.4)
    s.badge(1320, 940, 4)
    s.arrow([(1475, 410), (1475, 438)], '')
    s.arrow([(1600, 300), (1612, 300), (1612, 1032), (1160, 1032), (1160, 1012)], 'PHASE reports, input, audio, USB', 1605, 1052, anchor='end', dashed=True)

    s.legend(1350, 778, [(1, 'KWin flips a frame'), (2, 'host takes it (dma-buf)'),
                          (3, 'GPU converts + encodes'), (4, 'sent to Farstation')])
    s.text(1350, 885, 'Typical: ~16–19 ms from', 12, fill=DIM)
    s.text(1350, 901, 'KWin\'s commit to the screen.', 12, fill=DIM)
    s.save(path)


def windows(path):
    s = Svg(1640, 1080, 'Windows host: how the virtual monitors work (farpoint-idd)',
            'Windows 11 with an NVIDIA GPU. Windows sees plugged-in monitors; '
            'farpoint-idd copies each desktop image into shared textures that farpoint-host encodes.')
    s.zone(20, 90, 1290, 330, 'USER SESSION (console)', 'user')
    s.zone(20, 435, 1290, 380, 'WINDOWS DISPLAY STACK', 'kernel')
    s.zone(20, 830, 1290, 235, 'HARDWARE', 'hw')
    s.zone(1330, 90, 290, 975, 'FARSTATION (office)', 'remote')

    s.box(45, 130, 190, 110, 'Apps and games', ['draw with DirectX', '(windows, fullscreen)'])
    s.box(270, 120, 380, 280, 'DWM (Desktop Window Manager)', [
        'Composes the desktop for each',
        'monitor on the render GPU, only',
        'when something changed, on a grid',
        'of whole refresh periods (counted',
        'from performance-counter zero).',
        '',
        'Sees "Generic Monitor" outputs',
        'named like Farstation\'s monitors',
        '(EDID), arranged by the host.'])
    s.box(680, 120, 610, 280, 'farpoint-host.exe (SYSTEM, in the console session)', [
        '~started by the FarpointHost service; follows the desktop (sign-in, UAC)',
        '*Frame path',
        'wait on the output\'s event, read the shared state (seqlock)',
        'open the slot\'s texture by name (once per generation)',
        'keyed mutex: AcquireSync → GPU copy into an encoder frame → ReleaseSync',
        'NVENC encodes H.264 (under the device lock); AES-GCM; UDP',
        '*Control (device interface, SYSTEM/Administrators only)',
        'CONNECT / DISCONNECT: a monitor with the client\'s EDID and exact rate',
        'SET_VSYNC: phase lock (the rate places the refresh grid)',
        'arranges the displays; real displays off during a session'], accent=True)

    s.box(45, 475, 220, 315, 'IddCx', [
        'Windows\' Indirect',
        'Display class',
        'extension: makes a',
        'user-mode driver\'s',
        'monitors look real;',
        'calls the driver back',
        'for modes, swap',
        'chains and ioctls',
        '',
        '~UMDF framework: the',
        '~driver runs inside',
        '~WUDFHost.exe as',
        '~LOCAL SERVICE'])
    s.box(290, 460, 1000, 340, 'farpoint_idd.dll  (IddCx user-mode driver, device Root\\FarpointIdd)', [], accent=True)
    for i, x in enumerate((305, 610)):
        s.box(x, 503, 290, 280, f'Monitor {i}', [
            'connected by the host\'s',
            '  CONNECT (client EDID, modes,',
            '  exact refresh num/den)',
            'swap chain worker thread:',
            '  ReleaseAndAcquireBuffer →',
            '  the new desktop image (a GPU',
            '  surface) → GPU copy into a free',
            '  slot of 3 shared textures',
            '  (keyed mutex) → publish it in',
            '  the shared state → signal',
            '  the output\'s event',
            '~all slots busy: dropped; the',
            '~desktop never waits'], small=True, fill=LILAC_LIGHT)
    s.box(915, 503, 360, 280, 'Shared objects (Global\\)', [
        'FarpointIdd-State',
        '  file mapping; per output: gen, slot,',
        '  size, GPU LUID, refresh, times',
        'FarpointIdd-Frame-N',
        '  event: a new frame is published',
        'FarpointIdd-Tex-N-gen-slot',
        '  shared D3D11 textures (NT handles)',
        '  on the render GPU',
        '',
        '~the driver picks the NVIDIA GPU as render',
        '~adapter, so frames stay on the encoder\'s',
        '~GPU (no trip through system memory)'], small=True)

    s.box(45, 870, 960, 175, 'NVIDIA GPU (render adapter)', [])
    for x, t, l in ((65, '3D engine', ['DWM composes,', 'the driver copies']), (380, 'Shared textures', ['3 per monitor,', 'stay in video memory']),
                    (695, 'NVENC', ['H.264 (host,', 'h264_nvenc)'])):
        s.box(x, 905, 290, 115, t, l, small=True)
    s.box(1035, 890, 255, 140, 'Network', ['Wired Ethernet', '(Wi-Fi works, less steady)'])

    s.box(1350, 130, 250, 280, 'farpoint-client', [
        'the same client as for',
        'Linux: decode (VA-API),',
        'page-flip each frame',
        'just before the real',
        'monitor\'s refresh',
        '',
        'reports how early or',
        'late frames arrive',
        '(PHASE) every second'], accent=True)
    s.box(1350, 440, 250, 110, 'Real monitors', ['on Farstation\'s desk'])
    s.box(1350, 580, 250, 170, 'Back to the host', ['keyboard and mouse', '(SendInput)', 'microphone (VAC)', 'webcam (virtual camera)', 'USB (usbip-win2)'])

    s.arrow([(235, 185), (268, 185)], '')
    s.arrow([(155, 402), (155, 473)], '', dashed=True)
    s.arrow([(270, 300), (155, 300), (155, 402)], 'present', 165, 292, anchor='start', dashed=True)
    s.arrow([(265, 640), (303, 640)], '', color=LILAC_DARK, width=2.4)
    s.badge(284, 664, 1)
    s.arrow([(595, 640), (608, 640)], '')
    s.arrow([(900, 640), (913, 640)], '', color=LILAC_DARK, width=2.4)
    s.badge(906, 615, 2)
    s.arrow([(1110, 501), (1110, 402)], 'event + state +\ntexture by name', 1098, 440, anchor='end', color=LILAC_DARK, width=2.4)
    s.badge(1122, 455, 3)
    s.arrow([(1230, 402), (1230, 501)], 'ioctls', 1242, 455, anchor='start', dashed=True)
    s.arrow([(1095, 785), (1095, 850), (840, 850), (840, 903)], 'host: GPU copy + NVENC', 1107, 838, anchor='start', color=LILAC_DARK, width=2.4)
    s.badge(1083, 815, 4)
    s.arrow([(1290, 260), (1316, 260), (1316, 875), (1200, 875), (1200, 888)], '', color=LILAC_DARK, width=2.4)
    s.arrow([(1290, 975), (1348, 975), (1348, 412)], 'UDP\nH.264', 1354, 1005, anchor='start', color=LILAC_DARK, width=2.4)
    s.badge(1320, 955, 5)
    s.arrow([(1475, 410), (1475, 438)], '')
    s.arrow([(1600, 300), (1612, 300), (1612, 1052), (1160, 1052), (1160, 1032)], 'PHASE reports, input, audio, USB', 1605, 1072, anchor='end', dashed=True)

    s.legend(1350, 782, [(1, 'DWM hands over an image'), (2, 'driver copies it to a slot'),
                          (3, 'host finds it (event)'), (4, 'GPU copy + NVENC'), (5, 'sent to Farstation')])
    s.text(1350, 912, 'A host on Wi-Fi: ~18–24 ms', 12, fill=DIM)
    s.text(1350, 928, 'from composition to screen.', 12, fill=DIM)
    s.save(path)



def channel(s, x1, x2, y, direction, color, dashed=False, width=2.6):
    """A horizontal traffic line between the Farstation side (x1) and the host side (x2): direction 'up'
    (Farstation -> host), 'down' (host -> Farstation) or 'both'."""
    dash = ' stroke-dasharray="7 5"' if dashed else ''
    mid = f'tm-{color[1:]}'
    s.add(f'<defs><marker id="{mid}" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="5" markerHeight="5" '
          f'orient="auto-start-reverse"><path d="M0,0 L10,5 L0,10 z" fill="{color}"/></marker></defs>')
    a, b = (x1, x2) if direction != 'down' else (x2, x1)
    start = f' marker-start="url(#{mid})"' if direction == 'both' else ''
    s.add(f'<path d="M{a},{y} L{b},{y}" fill="none" stroke="{color}" stroke-width="{width}"{dash}{start} '
          f'marker-end="url(#{mid})"/>')


def network(path):
    s = Svg(1640, 1276, 'Farpoint on the network: what travels between Farstation and a host',
            'Every connection, its protocol and port, and where it starts and lands. All of it stays on the LAN: '
            'no server in between, nothing on the internet.')
    top, row_h = 128, 120
    s.zone(20, 92, 400, 1000, 'FARSTATION (client, office)', 'remote')
    s.zone(436, 92, 768, 1000, 'THE LAN (Ethernet, 1 Gb/s)', 'net')
    s.zone(1220, 92, 400, 1000, 'HOST (Linux or Windows workstation)', 'user')
    s.text(1190, 114, 'Farstation → host: upstream · host → Farstation: downstream', 12, fill=DIM, anchor='end')
    rows = [
        # (name, color, direction, dashed, protocol line, contents lines, client box, host box)
        ('Discovery', CTRL, 'both', True, 'UDP 47100, broadcast · plain text (nothing secret)',
         ['FARPOINT_DISCOVER v=2  →  FARPOINT_HOST name key mac state os',
          'every few seconds while the machine list is open; answered mid-session too'],
         ('farpoint-chooser', ['the machine list: Available,', 'In use, Off or asleep;', 'Add Machine finds new hosts']),
         ('farpoint-host', ['answers with its name, host key,', 'MAC (for waking) and whether', 'a session is running'])),
        ('Wake-on-LAN', CTRL, 'up', True, 'UDP 9, broadcast · the magic packet (MAC × 16)',
         ['sent by Wake in the machine list, or by the client when the host doesn\'t answer',
          '(the host\'s MAC comes from pairing and discovery)'],
         ('farpoint-chooser / client', ['Wake button, double-click on', 'a sleeping machine, or', 'farpoint-client --wake MAC']),
         ('Ethernet adapter', ['firmware, not software: wakes', 'the PC from sleep or off', '(BIOS: ErP off, WoL on)'])),
        ('Control', CTRL, 'both', False, 'TCP 47100 · TLS 1.3, certificates pinned at pairing · text lines',
         ['setup: HELLO, MONITOR (EDID, mode)  →  WELCOME, STREAM, AUDIO, GO',
          'KEY / REL / WHEEL input · PING/PONG clock · PHASE · STATS · KEYFRAME · MIC, CAM · BYE'],
         ('farpoint-client', ['keyboard and mouse (evdev,', 'grabbed) → KEY, REL, WHEEL;', 'timing → PHASE; stats each second']),
         ('farpoint-host session', ['input → uinput (Linux) or', 'SendInput (Windows); PHASE →', 'the driver\'s vblank timing'])),
        ('Video, one stream per monitor', VIDEO, 'down', False,
         'UDP → Farstation port 47101 · AES-128-GCM · FPV1 header',
         ['H.264 frames cut into ≤ 1400-byte datagrams; no retransmission: a lost',
          'packet drops the frame and the client asks for a keyframe (KEYFRAME loss)'],
         ('farpoint-client', ['16 MB receive buffer → whole', 'frames → VA-API decode (Intel', 'UHD) → page flip before refresh']),
         ('farpoint-host', ['farpoint-drm / farpoint-idd frame', '→ VA-API (AMD) or NVENC', '(NVIDIA) H.264 → encrypt, send'])),
        ('Desktop sound', AUDIO, 'down', False, 'UDP → port 47101 (beside the video) · AES-128-GCM · FPA1',
         ['Opus, 48 kHz stereo, 5 ms packets, each stamped with the host clock time',
          'it was played: Farstation plays it in step with the picture'],
         ('farpoint-client', ['Opus decode → PipeWire →', 'speakers or a Bluetooth', 'headset (sidebar switches them)']),
         ('farpoint-host', ['Linux: PipeWire virtual sink', '"Farstation"; Windows: VAC', 'cable 1 (WASAPI loopback)'])),
        ('Microphone', AUDIO, 'up', False, 'UDP → the host\'s session socket · AES-128-GCM · FPM1',
         ['Opus, 48 kHz mono, 10 ms packets; only while an application on the host',
          'has the microphone open (the host sends MIC on=1 / on=0)'],
         ('farpoint-client', ['PipeWire capture: headset,', 'USB or any Farstation mic', '']),
         ('farpoint-host', ['Linux: PipeWire virtual source;', 'Windows: VAC cable 2, named', '"Farstation" (default input)'])),
        ('Webcam', CAM, 'up', False, 'TCP 47100 · a TLS connection of its own · FPC1 + JPEG',
         ['"CAM w h fps", then the camera\'s own MJPEG frames (1280×720 at 30 fps);',
          'only while an application uses the camera (CAM on=1 / on=0)'],
         ('farpoint-client', ['V4L2 camera on Farstation;', 'frames passed on unchanged', '']),
         ('farpoint-host', ['decodes to YUYV → Linux:', 'v4l2loopback camera; Windows:', 'Media Foundation virtual camera'])),
        ('Remote USB, one connection per device', USB, 'both', False,
         'TCP 47100 · a TLS connection per device · USB/IP inside',
         ['"USB busid … id=vid:pid", then the kernels\' own USB/IP bytes, relayed:',
          'plain USB/IP has no encryption or authentication, so Farpoint wraps it in TLS'],
         ('usbip-host (kernel)', ['takes the plugged-in device;', '↔ loopback ↔ farpoint-client', '(relay into TLS)']),
         ('vhci-hcd / usbip-win2', ['relay ↔ loopback ↔ virtual USB', 'port: the device appears', 'as if plugged into the PC'])),
    ]
    for i, (name, color, direction, dashed, proto, contents, cbox, hbox) in enumerate(rows):
        y = top + i * row_h
        s.box(40, y, 360, 104, cbox[0], cbox[1], small=False)
        s.box(1240, y, 360, 104, hbox[0], hbox[1], small=False)
        s.add(f'<rect x="436" y="{y + 2}" width="6" height="100" fill="{color}"/>')
        s.text(456, y + 20, name, 14, weight='bold')
        s.text(456, y + 38, proto, 12.5, fill=LILAC_DARK if color == VIDEO else color if color != CTRL else DIM,
               weight='bold')
        channel(s, 404, 1236, y + 54, direction, color, dashed)
        s.text(456, y + 78, contents[0], 12)
        s.text(456, y + 95, contents[1], 12)
    y = 1120
    s.text(30, y, 'Security', 14, weight='bold')
    s.text(30, y + 20, 'Pairing: the host\'s pairing code proves it once; then both sides pin each other\'s certificate (TLS 1.3, '
           'P-256). Media keys are derived from each session\'s TLS connection (key exporter), so video,', 12.5)
    s.text(30, y + 37, 'sound, microphone and webcam are encrypted with keys that change every session. Discovery and '
           'Wake-on-LAN carry nothing secret.', 12.5)
    s.text(30, y + 66, 'Ports', 14, weight='bold')
    s.text(30, y + 86, 'Host: TCP 47100 (control, webcam, USB) and UDP 47100 (discovery) — the Arch, Debian and Fedora '
           'packages and the Windows installer open them. Farstation receives video and sound on UDP 47101.', 12.5)
    s.text(30, y + 103, 'Session video goes out from the host program itself (Windows: a firewall rule for the program). '
           'Nothing listens on Farstation except that session port.', 12.5)
    x = 30
    for color, label in ((VIDEO, 'video'), (AUDIO, 'sound, microphone'), (CAM, 'webcam'), (USB, 'remote USB'),
                         (CTRL, 'control, discovery, wake (dashed: broadcast)')):
        s.add(f'<rect x="{x}" y="{y + 128}" width="18" height="10" fill="{color}"/>')
        s.text(x + 24, y + 138, label, 12)
        x += 24 + len(label) * 7.4 + 22
    s.save(path)


def bandwidth(path):
    s = Svg(1640, 1296, 'Farpoint network bandwidth: estimates by use',
            'Per Farstation, on the wire (Ethernet, including Farpoint\'s and the network\'s packet overhead, about 8% '
            'for video). 60 Hz monitors, default settings (--bitrate 40 for 1920×1080, scaled by pixel count).')
    # ---- per stream
    s.zone(20, 92, 1600, 520, 'WHAT EACH STREAM COSTS', 'net')
    cols = (44, 420, 560, 760)
    y = 140
    for x, h in zip(cols, ('Stream', 'Direction', 'On the wire', 'When, and why')):
        s.text(x, y, h, 12.5, fill=DIM, weight='bold')
    s.add(f'<line x1="40" y1="{y + 8}" x2="1600" y2="{y + 8}" stroke="#d9d4cc"/>')
    table = [
        (VIDEO, 'Video, 1920×1080', 'down', '43 Mb/s', 'per monitor while its picture changes (40 Mb/s H.264)'),
        (VIDEO, 'Video, 2560×1440', 'down', '77 Mb/s', 'per monitor while its picture changes (71 Mb/s)'),
        (VIDEO, 'Video, 3440×1440 (ultrawide)', 'down', '104 Mb/s', 'per monitor (96 Mb/s)'),
        (VIDEO, 'Video, 3840×2160 (4K)', 'down', '173 Mb/s', 'per monitor (160 Mb/s)'),
        (VIDEO, 'Video, still picture', 'down', '~0–1 Mb/s', 'Linux host: frames only when the desktop changes; Windows: '
                                                       'NVENC stays under the same caps, usually below them'),
        (AUDIO, 'Desktop sound', 'down', '0.3 Mb/s', 'Opus 128 kb/s in 5 ms packets (200 a second), whenever the PC plays sound'),
        (AUDIO, 'Microphone', 'up', '0.15 Mb/s', 'Opus 64 kb/s in 10 ms packets, only while an application has it open'),
        (CAM, 'Webcam', 'up', '15–30 Mb/s *', 'the camera\'s MJPEG at 1280×720, 30 fps; depends on the camera and the scene; '
                                              'only while in use'),
        (CTRL, 'Keyboard, mouse, clock, stats', 'up', '< 0.1 Mb/s', 'about 1 Mb/s * while a 1000 Hz gaming mouse moves'),
        (USB, 'USB drive, copying', 'either', 'up to ~420 Mb/s', 'measured 52 MB/s (USB 3 flash drive); only during the copy; '
                                                            'takes what the link has left'),
        (USB, 'USB audio (headset, USB mic)', 'either', '~2–3 Mb/s *', '48 kHz isochronous audio over USB/IP, while in use'),
        (USB, 'USB controller, receiver dongle', 'either', '< 0.1 Mb/s', 'small reports; idle devices cost nothing'),
        (CTRL, 'Discovery, Wake-on-LAN', '—', 'negligible', 'a few small packets while the machine list is open'),
    ]
    for i, (color, name, d, rate, note) in enumerate(table):
        y = 172 + i * 31
        s.add(f'<rect x="44" y="{y - 11}" width="10" height="13" fill="{color}"/>')
        s.text(62, y, name, 13)
        s.text(cols[1], y, {'down': '↓ down', 'up': '↑ up', 'either': '↕ either'}.get(d, d), 13)
        s.text(cols[2], y, rate, 13, weight='bold')
        s.text(cols[3], y, note, 12.5, fill=DIM)
    s.text(44, 588, '* estimates (not measured in Farpoint). Down = host → Farstation, up = Farstation → host. '
           'Video at 120 Hz costs the same per second: the bitrate is per second, frames get smaller.', 12, fill=DIM,
           italic=True)
    # ---- scenarios
    top = 640
    s.zone(20, top, 1600, 604, 'TYPICAL USE (two 2560×1440 monitors unless noted)', 'net')
    x0, scale = 560, 1.0     # 1 Mb/s = 1 px; the axis runs to 1000 Mb/s
    axis_y = top + 52
    for v in range(0, 1001, 100):
        x = x0 + v * scale
        s.add(f'<line x1="{x}" y1="{axis_y}" x2="{x}" y2="{top + 572}" stroke="#e3dfe6"/>')
        s.text(x, axis_y - 6, f'{v}', 11, fill=DIM, anchor='middle')
    s.text(x0 - 10, axis_y - 6, 'Mb/s', 11, fill=DIM, anchor='end')
    gx = x0 + 940 * scale
    s.add(f'<line x1="{gx}" y1="{axis_y}" x2="{gx}" y2="{top + 572}" stroke="#b5433a" stroke-width="2" '
          f'stroke-dasharray="6 4"/>')
    s.text(gx - 6, top + 588, 'gigabit Ethernet: ~940 Mb/s usable', 12, fill='#b5433a', anchor='end', weight='bold')
    scenarios = [
        ('Idle desktop, reading', 'nothing moving on either monitor',
         [(VIDEO, 1)], [(CTRL, 0.1)], '~1 Mb/s', '< 0.1 Mb/s'),
        ('Office work', 'typing, scrolling: one monitor changing at a time',
         [(VIDEO, 77), (AUDIO, 0.3)], [(CTRL, 0.1)], 'up to 77 Mb/s (bursts)', '< 0.1 Mb/s'),
        ('Watching a video', 'full screen on one monitor, with sound',
         [(VIDEO, 77), (AUDIO, 0.3)], [(CTRL, 0.1)], '77 Mb/s', '< 0.1 Mb/s'),
        ('Gaming', 'both monitors moving, sound, mic for voice chat',
         [(VIDEO, 154), (AUDIO, 0.3)], [(AUDIO, 0.15), (CTRL, 1)], '155 Mb/s', '~1 Mb/s'),
        ('Gaming + video call', 'as above, plus the webcam',
         [(VIDEO, 154), (AUDIO, 0.3)], [(CAM, 25), (AUDIO, 0.15), (CTRL, 1)], '155 Mb/s', '~26 Mb/s'),
        ('Office work + copying to a USB drive', 'files from the PC onto a stick at Farstation',
         [(VIDEO, 77), (AUDIO, 0.3), (USB, 420)], [(CTRL, 0.1)], 'up to ~500 Mb/s', '< 0.1 Mb/s (+ TCP ACKs)'),
        ('Two 4K monitors, full motion', '3840×2160 each, gaming or video',
         [(VIDEO, 346), (AUDIO, 0.3)], [(AUDIO, 0.15), (CTRL, 1)], '346 Mb/s', '~1 Mb/s'),
        ('Two Farstations, one uplink', 'two desks, both gaming at 2560×1440, through one switch port',
         [(VIDEO, 308), (AUDIO, 0.6)], [(AUDIO, 0.3), (CTRL, 2)], '309 Mb/s', '~2 Mb/s'),
        ('Two Farstations + a USB copy', 'the busiest realistic case on one gigabit link',
         [(VIDEO, 308), (AUDIO, 0.6), (USB, 420)], [(CTRL, 2)], '~730 Mb/s', '~2 Mb/s'),
    ]
    for i, (name, sub, down, up, dlabel, ulabel) in enumerate(scenarios):
        y = top + 70 + i * 55
        s.text(44, y + 14, name, 13.5, weight='bold')
        s.text(44, y + 32, sub, 12, fill=DIM)
        x = x0
        for color, v in down:
            w = max(v * scale, 1.5)
            s.add(f'<rect x="{x}" y="{y}" width="{w}" height="20" fill="{color}"/>')
            x += w
        s.text(x + 8, y + 15, '↓ ' + dlabel, 12.5, weight='bold')
        x = x0
        for color, v in up:
            w = max(v * scale, 1.5)
            s.add(f'<rect x="{x}" y="{y + 24}" width="{w}" height="10" fill="{color}" opacity="0.75"/>')
            x += w
        s.text(x + 8, y + 34, '↑ ' + ulabel, 11.5, fill=DIM)
    x = 44
    y = top + 588
    for color, label in ((VIDEO, 'video'), (AUDIO, 'sound, microphone'), (CAM, 'webcam'), (USB, 'remote USB'),
                         (CTRL, 'input, control')):
        s.add(f'<rect x="{x}" y="{y - 10}" width="18" height="10" fill="{color}"/>')
        s.text(x + 24, y, label, 12)
        x += 24 + len(label) * 7.4 + 22
    s.text(44, 1272, 'Averages hide bursts: each frame leaves at line rate (a 2560×1440 frame is ~150 KB, ~1.2 ms at '
           '1 Gb/s) and both monitors\' frames leave together. A switch with shallow buffers can drop', 12, fill=DIM)
    s.text(44, 1288, 'packets in those moments even far below the line; Farstation\'s 16 MB receive buffer absorbs its '
           'side. Pacing the packets on the host is the fix if loss shows up.', 12, fill=DIM)
    s.save(path)


if __name__ == '__main__':
    out = sys.argv[1]
    linux(out + '/linux-virtual-monitors.svg')
    windows(out + '/windows-virtual-monitors.svg')
    network(out + '/network-traffic.svg')
    bandwidth(out + '/network-bandwidth.svg')
