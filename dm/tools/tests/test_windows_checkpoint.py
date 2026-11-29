"""Checkpoint backup, exact route evidence, and status without a game or GPU."""

from contextlib import closing
import io
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest


SCRIPTS = Path(__file__).resolve().parents[3] / 'scripts'
sys.path.insert(0, str(SCRIPTS))
from windows_checkpoint import Observation, backup_save, pane_opacity, parse_extra_env, read_frame, SAVE_DB  # noqa: E402


SLOT_OPEN = b'[fs] open save:/slot_03/progress.sav -> 0x106e0\n'
MESH = b'[nvn] first mesh task draw completed (first 0, count 2)\n'
HID = b'[hid] DM_CTL press returned at 6603510 ms: id=0 sample=362 buttons=0x1 sticks=(0,0,0,0)\n'


def create_save(path, slot):
    with closing(sqlite3.connect(path)) as db:
        db.executescript('PRAGMA application_id=0x4e585356; PRAGMA user_version=1;'
                         'CREATE TABLE node(id INTEGER PRIMARY KEY, parent INTEGER, name BLOB, kind INTEGER, size INTEGER);'
                         "INSERT INTO node VALUES(1,NULL,x'',0,0)")
        db.execute('INSERT INTO node VALUES(2,1,?,0,0)', (slot,))
        db.execute('INSERT INTO node VALUES(3,2,?,1,81)', (b'progress.sav',))
        db.commit()


def forest_images(reference):
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        raise unittest.SkipTest('forest reference capture requires Pillow')
    scene = Image.new('RGB', (480, 270), (110, 150, 80))
    forest = scene.copy()
    ImageDraw.Draw(forest).rectangle((22, 13, 43, 21), fill=(215, 65, 35))
    forest.save(reference)
    return forest, scene


def publish_ppm(path, frame, image):
    path.write_bytes(f'P6\n# Vulkan present {frame}, source RGBA8\n480 270\n255\n'.encode() + image.tobytes())


class WindowsCheckpoint(unittest.TestCase):
    def test_extra_env_passes_only_player_switches(self):
        self.assertEqual(parse_extra_env(['DM_M4_PHASES=1', 'DM_M4_TARGET_DIFF=0']),
                         {'DM_M4_PHASES': '1', 'DM_M4_TARGET_DIFF': '0'})
        # The runner owns these: a caller cannot point the run at another game,
        # rewrite, shader library or save.
        for assignment in ('DM_GAME=x', 'DM_ROMFS=x', 'DM_SAVE=x', 'DM_VK_SHADERS=x', 'DM_CAPTURE_DIR=x', 'DM_CTL=x'):
            with self.subTest(assignment=assignment), self.assertRaises(ValueError):
                parse_extra_env([assignment])
        for assignment in ('DM_M4_PHASES', 'M4_PHASES=1', '=1'):
            with self.subTest(assignment=assignment), self.assertRaises(ValueError):
                parse_extra_env([assignment])

    def test_backup_copies_the_selected_slot_without_writing_the_source(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'original.sqlite3'
            create_save(source, b'slot_03')
            original = source.read_bytes()
            target = root / 'save-copy' / SAVE_DB
            self.assertEqual(backup_save(source, target, time.monotonic() + 5), 81)
            self.assertEqual(source.read_bytes(), original)
            self.assertEqual({p.name for p in root.iterdir()}, {'original.sqlite3', 'save-copy'})
            with closing(sqlite3.connect(target)) as copy:
                copy.execute('DELETE FROM node')
                copy.commit()
            self.assertEqual(source.read_bytes(), original)

    def test_backup_rejects_progress_in_the_wrong_slot(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'original.sqlite3'
            create_save(source, b'slot_02')
            with self.assertRaisesRegex(ValueError, 'lacks a non-empty save:/slot_03/progress.sav'):
                backup_save(source, root / 'save-copy' / SAVE_DB, time.monotonic() + 5)

    def test_route_requires_actual_vulkan_and_the_exact_successful_open(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ctl = root / 'input.txt'
            ctl.touch()
            obs = Observation(root, capture=True)
            path = root / 'overlay.arm'
            for n in (120, 180, 240, 300, 360):
                obs.drain(io.BytesIO(f'[nvn] skipped present #{n} (texture 2)\n'.encode()))
                obs.drive()
                self.assertEqual(ctl.read_bytes(), b'A~0.4\n' * ((n - 120) // 60))
                obs.drain(io.BytesIO(f'[nvn] Vulkan present #{n} (texture 2)\n'.encode()))
                obs.drive()
            self.assertEqual(ctl.read_bytes(), b'A~0.4\n' * 5)
            obs.drain(io.BytesIO(b'[fs] open save:/slot_02/progress.sav -> 0x23\n'
                                 b'[fs] open save:/slot_03/progress.sav.bak -> 0x24\n'
                                 b'[fs] open save:/slot_03/progress.sav -> 0x0\n' + MESH + HID))
            obs.drive()
            self.assertFalse(path.exists())
            self.assertFalse(obs.checkpoint['verified'])
            obs.drain(io.BytesIO(SLOT_OPEN))
            obs.drive()
            self.assertFalse(path.exists())
            obs.drain(io.BytesIO(MESH))
            obs.drive()
            self.assertEqual(path.read_bytes(), b'')
            self.assertTrue(obs.checkpoint['verified'])
            self.assertEqual(obs.data['last_acknowledged_hid']['line'], HID.decode().strip())

    def test_confirmation_stops_on_the_exact_open_even_in_one_log_batch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ctl = root / 'input.txt'
            ctl.touch()
            obs = Observation(root, capture=False)
            obs.drain(io.BytesIO(b'[nvn] Vulkan present #120 (texture 2)\n' + SLOT_OPEN))
            obs.drive()
            self.assertEqual(ctl.read_bytes(), b'')
            self.assertFalse(obs.checkpoint['verified'])
            self.assertFalse((root / 'overlay.arm').exists())

    def test_title_gate_requires_logo_and_label_before_any_confirmation(self):
        try:
            from PIL import Image, ImageDraw
        except ImportError:
            self.skipTest('title reference capture requires Pillow')
        from checkpoint_title import TitleMenu
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ctl = root / 'input.txt'
            ctl.touch()
            logo = Image.new('RGB', (640, 360))
            ImageDraw.Draw(logo).rectangle((210, 140, 314, 160), fill=(230, 185, 30))
            menu = logo.copy()
            ImageDraw.Draw(menu).text((260, 298), 'Options / SETTINGS', fill='white')
            reference = root / 'reference.png'
            menu.save(reference)
            obs = Observation(root, capture=False)
            obs.menu = TitleMenu(reference)
            obs.data['title'] = {'image': None}
            history = io.StringIO()
            for frame, image in ((120, logo), (180, menu)):
                obs.log_line(f'[nvn] Vulkan present #{frame} (texture 2)'.encode())
                (root / 'm4-latest.ppm').write_bytes(
                    f'P6\n# Vulkan present {frame}, source RGBA8\n640 360\n255\n'.encode() + image.tobytes())
                obs.capture_title(history, frame)
                self.assertEqual(ctl.read_bytes(), b'')
                obs.drive()
                if frame == 120:
                    self.assertIsNone(obs.data['title']['image'])
                    self.assertEqual(ctl.read_bytes(), b'')
            saved = root / obs.data['title']['image']
            self.assertEqual(read_frame(saved)[0], 180)
            self.assertEqual(ctl.read_bytes(), b'A~0.4\n')

    def test_performance_window_requires_forest_hud_and_contiguous_focused_post_load_presents(self):
        from checkpoint_performance import PerformanceWindow
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            reference = root / 'forest.png'
            forest, scene = forest_images(reference)
            wrong_scene = forest.copy()
            wrong_scene.paste((10, 10, 10), (0, 30, 480, 270))
            obs = Observation(root, capture=False)
            obs.data['title'] = {'image': 'title-p7.ppm'}
            obs.performance = PerformanceWindow(root, reference, frames=3, no_progress_seconds=600)
            obs.performance.start(0)
            ctl = root / 'input.txt'
            ctl.touch()
            (root / 'movement.arm').write_text('19\n')
            history = io.StringIO()
            transition = 0

            def present(n, image, foreground=True, lock='unlocked', *, regained=False):
                nonlocal transition
                publish_ppm(root / 'm4-latest.ppm', n, image)
                frame = obs.capture_frame(history)
                # Deterministic times model the PPM's mtime and the most recent session transition.
                mesh_time = obs.checkpoint['first_mesh_unix_time'] or 1000
                frame['unix_time'] = mesh_time + n - 10
                if regained:
                    transition = frame['unix_time'] + 0.1
                session = {'foreground': foreground, 'lock_state': lock, 'observed_unix_time': transition}
                obs.update_performance(n, frame, session)
                obs.drive()
                return [row['frame'] for row in obs.performance.state['frames']]

            self.assertEqual(present(8, forest), [])
            obs.log_line(SLOT_OPEN)
            obs.log_line(MESH)
            self.assertEqual(present(9, forest), [])  # PPM older than mesh, even though just read
            self.assertEqual(present(11, scene), [])  # scene without the HUD
            self.assertEqual(present(12, wrong_scene), [])  # HUD without the scene
            self.assertEqual(present(13, forest), [13])
            self.assertEqual(present(14, forest, lock='unknown'), [])
            self.assertEqual(present(15, forest, regained=True), [])  # captured before readiness
            self.assertEqual(present(16, forest), [16])
            self.assertEqual(present(18, forest), [18])  # cannot bridge a missing present
            self.assertEqual(present(19, forest), [18, 19])
            self.assertEqual(present(20, forest), [18, 19, 20])
            obs.publish()
            result = json.loads((root / 'status.json').read_text())['performance']
            self.assertEqual(result['status'], 'complete')
            self.assertEqual([row['interval_s'] for row in result['frames']], [None, 1, 1])
            for row in result['frames']:
                self.assertTrue(row['foreground'] and row['matched'])
                self.assertEqual(row['lock_state'], 'unlocked')
                self.assertEqual(read_frame(root / row['image'])[0], row['frame'])
            self.assertEqual(len(list((root / 'performance-frames').glob('*.ppm'))), 3)
            self.assertEqual(ctl.read_bytes(), b'')
            self.assertTrue((root / 'movement.arm').exists())

    def test_performance_deadlines_are_not_extended_by_presents_or_focus_churn(self):
        from checkpoint_performance import PerformanceWindow
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            reference = root / 'forest.png'
            forest, _ = forest_images(reference)
            obs = Observation(root, capture=False)
            unlocked = {'foreground': True, 'lock_state': 'unlocked', 'observed_unix_time': 0}
            unfocused = unlocked | {'foreground': False}
            obs.performance = PerformanceWindow(root, reference, frames=3, no_progress_seconds=180)
            obs.performance.start(0)
            for n in range(1, 7):
                obs.log_line(f'[nvn] Vulkan present #{60 * n} (texture 2)'.encode())
                obs.update_performance(30 * n, None, unlocked)
            self.assertEqual(obs.performance.state['reason'], 'no_progress_awaiting_title_menu')

            obs.performance = PerformanceWindow(root, reference, frames=3, no_progress_seconds=600)
            obs.performance.start(0)
            obs.update_performance(0, None, unfocused)
            obs.update_performance(134, None, unfocused)
            self.assertIsNone(obs.performance.stop_reason)
            obs.update_performance(135, None, unfocused)
            self.assertEqual(obs.performance.stop_reason, 'performance_session_unqualified')
            self.assertEqual(obs.performance.state['reason'], 'session_not_foreground')

            obs.performance = PerformanceWindow(root, reference, frames=3, no_progress_seconds=600)
            obs.performance.start(0)
            obs.data['title'] = {'image': 'title-p7.ppm'}
            obs.log_line(SLOT_OPEN)
            obs.log_line(MESH)
            mesh_time = obs.checkpoint['first_mesh_unix_time']
            image = root / 'last.ppm'
            publish_ppm(image, 1, forest)
            obs.update_performance(4, {'frame': 1, 'unix_time': mesh_time + 4, 'image': 'last.ppm', 'black': False}, unlocked)
            obs.update_performance(60, None, unfocused)
            publish_ppm(image, 2, forest)
            obs.update_performance(80, {'frame': 2, 'unix_time': mesh_time + 80, 'image': 'last.ppm', 'black': False}, unlocked)
            obs.update_performance(124, None, unlocked)
            self.assertEqual(obs.performance.stop_reason, 'performance_window_stalled')
            self.assertEqual(obs.performance.state['best_consecutive_frames'], 1)

    def test_performance_allows_one_loading_fade_and_expires_on_a_wrong_scene(self):
        from checkpoint_performance import PerformanceWindow
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            reference = root / 'forest.png'
            _, wrong_scene = forest_images(reference)
            black = wrong_scene.copy()
            black.paste((0, 0, 0), (0, 0, 480, 270))
            obs = Observation(root, capture=False)
            obs.data['title'] = {'image': 'title-p7.ppm'}
            obs.log_line(SLOT_OPEN)
            obs.log_line(MESH)
            mesh_time = obs.checkpoint['first_mesh_unix_time']
            obs.performance = PerformanceWindow(root, reference, frames=3, no_progress_seconds=1350)
            obs.performance.start(0)
            session = {'foreground': True, 'lock_state': 'unlocked', 'observed_unix_time': 0}
            history = io.StringIO()
            # A real load can have long black and unmatched nonblack periods.
            # Repeating those transitions must not keep the runner alive.
            for n, elapsed, image in ((1, 10, black), (2, 750, wrong_scene), (3, 1800, black),
                                      (4, 2099, wrong_scene), (5, 2100, wrong_scene)):
                publish_ppm(root / 'm4-latest.ppm', n, image)
                frame = obs.capture_frame(history)
                frame['unix_time'] = mesh_time + elapsed
                obs.update_performance(elapsed, frame, session)
            result = obs.performance.state
            self.assertEqual(result['last_progress']['milestone'], 'loading_fade_cleared')
            self.assertEqual(result['last_progress']['elapsed_s'], 750)
            self.assertEqual(result['reason'], 'no_progress_awaiting_visible_forest')
            self.assertEqual(obs.performance.stop_reason, 'performance_no_progress')

    def test_black_capture_checks_every_rgb_byte(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'last.ppm'
            header = b'P6\n# Vulkan present 657, source BGRA8\n2 1\n255\n'
            path.write_bytes(header + bytes(6))
            frame, _, black = read_frame(path)
            self.assertEqual(frame, 657)
            self.assertTrue(black)
            path.write_bytes(header + bytes(5) + b'\1')
            self.assertFalse(read_frame(path)[2])
            path.write_bytes(header + bytes(5))
            with self.assertRaisesRegex(ValueError, 'incomplete frame payload'):
                read_frame(path)

    def test_opacity_requires_the_known_supported_draw_and_finite_inputs(self):
        terms = {'status': 'paired', 'ps_inputs': '0.75,0.5,0.5', 'vs_inputs': '1,1,1,1',
                 'opacity_scope': 'source_alpha_blend', 'next_opacity_scope': 'source_alpha_blend',
                 'next_status': 'matched', 'next_ps_inputs': '0.5,0.25,0.5', 'next_vs_inputs': '0,0.5,1,0.25'}
        self.assertEqual(pane_opacity(terms, '', True), 0.5)
        self.assertEqual(pane_opacity(terms, 'next_', True), (0.0, 0.1875, 0.375, 0.09375))
        self.assertEqual(pane_opacity(terms, '', False), 'unavailable')
        self.assertEqual(pane_opacity(terms | {'next_status': 'no_matching_draw'}, 'next_', True), 'unavailable')
        self.assertEqual(pane_opacity(terms | {'opacity_scope': 'fragment_alpha_only'}, '', True), 'unavailable')
        self.assertEqual(pane_opacity(terms | {'ps_inputs': '0.75,NaN,0.5'}, '', True), 'unavailable')

    @unittest.skipUnless(sys.platform == 'win32' and os.environ.get('DM_WINARM64_M2_DIR'),
                         'requires the native overlay fixture from build_host.cmd')
    def test_blit_must_cover_the_presented_crop_not_the_whole_backing(self):
        fixture = Path(os.environ['DM_WINARM64_M2_DIR']) / 'm4_overlay_smoke.exe'
        for mode in ('inside', 'outside'):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / 'overlay.arm').touch()
                env = dict(os.environ, DM_CAPTURE_DIR=tmp, DM_OVERLAY_CAPTURE='1',
                           DM_OVERLAY_VS='01' + '00' * 7, DM_OVERLAY_PS='02' + '00' * 7,
                           DM_OVERLAY_BLIT='03' + '00' * 7 + ':1',
                           DM_OVERLAY_PS_INPUTS='1:0', DM_OVERLAY_VS_INPUTS='1:0')
                result = subprocess.run([fixture, mode], env=env, capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
                fields = dict(line.split('\t', 1) for line in (root / 'overlay-w1-p2.tsv').read_text().splitlines())
                if mode == 'outside':
                    self.assertEqual((fields['status'], fields['before'], fields['next_status']),
                                     ('unlinked_target', 'unavailable', 'unlinked_target'))
                else:
                    self.assertEqual((fields['link'], fields['status'], fields['next_status']), ('blit', 'paired', 'matched'))
                    self.assertEqual((fields['ps_inputs'], fields['next_ps_inputs']), ('1', '0.75'))
                    self.assertEqual((root / fields['before']).read_bytes().split(b'\n255\n', 1)[1],
                                     bytes([0, 0, 0, 8, 16, 32, 0, 0, 0, 1, 0, 0]))
                    self.assertEqual((root / fields['after']).read_bytes().split(b'\n255\n', 1)[1], bytes(12))

    @unittest.skipUnless(os.name == 'nt', 'requires Windows file sharing semantics')
    def test_busy_status_reader_does_not_interrupt_live_player(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            obs = Observation(root, capture=False)
            obs.data.update(phase='running', milestone='startup')
            obs.publish()
            path = root / 'status.json'
            with path.open('rb') as held:
                obs.data['milestone'] = 'title_menu'
                obs.publish()
                self.assertEqual(json.load(held)['milestone'], 'startup')
            obs.data['milestone'] = 'slot_open'
            obs.publish()
            self.assertEqual(json.loads(path.read_text())['milestone'], 'slot_open')
            self.assertFalse((root / 'status.json.tmp').exists())

    def test_status_keeps_stopped_errors_and_does_not_invent_checkpoint_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            obs = Observation(root, capture=False)
            obs.drain(io.BytesIO(b'[nvn] Vulkan present #60 (texture 2)\n[RED] missing shader\n'))
            obs.data.update(pid=271, phase='stopped', exit_code=1, reason='host_exited', error='[RED] missing shader')
            obs.publish()
            result = subprocess.run([sys.executable, str(SCRIPTS / 'windows_checkpoint.py'),
                                     'status', '--run-dir', str(root)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            state = json.loads(result.stdout)
            self.assertEqual((state['pid'], state['foreground'], state['exit_code']), (271, False, 1))
            self.assertEqual(state['error'], '[RED] missing shader')
            self.assertEqual(state['last_present']['frame'], 60)
            self.assertGreaterEqual(state['last_present_age_s'], 0)
            self.assertFalse(state['checkpoint']['verified'])


if __name__ == '__main__':
    unittest.main()
