from paths import ROOT
import importlib.util
import unittest
from unittest import mock


spec = importlib.util.spec_from_file_location(
    'uncharted_launcher', ROOT / 'launcher/uncharted_launcher.py')
launcher = importlib.util.module_from_spec(spec)
spec.loader.exec_module(launcher)

SIZE, MINIMUM = (1475, 1075), (1300, 950)  # the launcher's default and minimum at 125% scaling
FULL_HD = (1920, 1032)  # work area of a 1080p screen with the taskbar


class WindowPlacementTests(unittest.TestCase):
    def test_default_size_fits_a_scaled_screen(self):
        geometry, minimum = launcher.window_placement('', SIZE, MINIMUM, FULL_HD)
        self.assertEqual(geometry, '1475x1032+222+0')
        self.assertEqual(minimum, (1300, 950))

    def test_minimum_never_exceeds_the_screen(self):
        geometry, minimum = launcher.window_placement('', SIZE, MINIMUM, (1280, 680))
        self.assertEqual(minimum, (1280, 680))
        self.assertEqual(geometry, '1280x680+0+0')

    def test_default_is_centred_when_it_fits(self):
        geometry, _ = launcher.window_placement(None, (1180, 860), (1040, 760), (2560, 1400))
        self.assertEqual(geometry, '1180x860+690+270')

    def test_saved_geometry_is_kept(self):
        geometry, _ = launcher.window_placement('1400x980+100+20', SIZE, MINIMUM, FULL_HD)
        self.assertEqual(geometry, '1400x980+100+20')

    def test_saved_geometry_on_a_monitor_to_the_left(self):
        desktop = (-1920, 0, 3840, 1080)
        geometry, _ = launcher.window_placement('1400x980+-1800+40', SIZE, MINIMUM, FULL_HD, desktop)
        self.assertEqual(geometry, '1400x980+-1800+40')

    def test_saved_geometry_off_screen_falls_back_to_default(self):
        # The monitor it was on is gone.
        geometry, _ = launcher.window_placement('1400x980+2500+40', SIZE, MINIMUM, FULL_HD)
        self.assertEqual(geometry, '1475x1032+222+0')

    def test_saved_size_is_clamped(self):
        geometry, _ = launcher.window_placement('5000x900+10+10', SIZE, MINIMUM, FULL_HD)
        self.assertEqual(geometry, '1920x950+10+10')

    def test_garbage_is_ignored(self):
        for saved in ('big', '1400x980', 42, '0x0+a+b'):
            geometry, _ = launcher.window_placement(saved, SIZE, MINIMUM, FULL_HD)
            self.assertEqual(geometry, '1475x1032+222+0')


class RememberWindowTests(unittest.TestCase):
    def window(self, state, geometry='1400x980+100+20'):
        instance = launcher.Launcher.__new__(launcher.Launcher)
        instance.app = {}
        instance.root = mock.Mock()
        instance.root.state.return_value = state
        instance.root.geometry.return_value = geometry
        return instance

    def test_normal_window_saves_its_geometry(self):
        instance = self.window('normal')
        instance.remember_window()
        self.assertEqual(instance.app, {'launcher_maximized': False, 'launcher_geometry': '1400x980+100+20'})

    def test_maximised_window_keeps_its_restored_geometry(self):
        instance = self.window('zoomed')
        instance.app['launcher_geometry'] = '1300x950+5+5'
        instance.remember_window()
        self.assertEqual(instance.app, {'launcher_maximized': True, 'launcher_geometry': '1300x950+5+5'})

    def test_errors_do_not_block_closing(self):
        instance = self.window('normal')
        instance.root.state.side_effect = RuntimeError
        instance.remember_window()
        self.assertEqual(instance.app, {})


if __name__ == '__main__':
    unittest.main()
