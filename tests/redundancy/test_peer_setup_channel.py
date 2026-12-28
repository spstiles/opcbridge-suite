import ast
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'redundancy'))
import enrollment

ROOT = Path(__file__).resolve().parents[2]


class PeerSetupTests(unittest.TestCase):
    def handler(self, member='peer2', body=b'{"action":"summary"}'):
        tree = ast.parse((ROOT / 'redundancy/screen_sync.py').read_text())
        source = next(node for node in ast.walk(tree) if isinstance(node, ast.ClassDef) and node.name == 'ScreenSource')
        method = next(node for node in source.body if isinstance(node, ast.FunctionDef) and node.name == 'do_POST')
        scope = {'other': 'peer2', 'json': json}
        exec(compile(ast.Module(body=[method], type_ignores=[]), '<peer-setup-handler>', 'exec'), scope)
        responses = []
        handler = types.SimpleNamespace(
            connection=types.SimpleNamespace(getpeercert=lambda: {'subject': ((('commonName', member),),)}),
            path='/accounts-action', headers={'Content-Length': str(len(body))}, rfile=io.BytesIO(body),
            reply=lambda payload, status=200: responses.append((status, payload)),
            send_error=lambda status: responses.append((status, {})),
            apply_request=lambda **kwargs: responses.append(('workspace', kwargs)))
        return scope['do_POST'], handler, responses

    def test_only_the_enrolled_peer_can_relay_setup_and_errors_are_preserved(self):
        for member in ('peer2', 'witness'):
            action, handler, responses = self.handler(member)
            with patch.object(enrollment, 'control_request', return_value=(409, {'ok': False, 'error': 'Quorum unavailable'})) as relay:
                action(handler)
                if member == 'peer2':
                    relay.assert_called_once_with('/accounts-action', {'action': 'summary'})
                    self.assertEqual(responses, [(409, {'ok': False, 'error': 'Quorum unavailable'})])
                else:
                    relay.assert_not_called()
                    self.assertEqual(responses[0][0], 403)

    def test_invalid_setup_payload_never_reaches_the_privileged_helper(self):
        action, handler, responses = self.handler(body=b'not json')
        with patch.object(enrollment, 'control_request') as relay:
            action(handler)
            relay.assert_not_called()
        self.assertEqual(responses[0][0], 400)

    def test_installer_starts_peer_channel_for_existing_enrollment_but_not_standalone(self):
        for enrolled in (False, True):
            with self.subTest(enrolled=enrolled), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                units = directory / 'units'
                units.mkdir()
                quorum = directory / 'quorum'
                if enrolled:
                    (quorum / 'peer').mkdir(parents=True)
                    (quorum / 'peer/etcd.json').write_text('{}')
                script = directory / 'installer.sh'
                script.write_text((ROOT / 'redundancy/install-quorum-unit.sh').read_text()
                                  .replace('/etc/systemd/system', str(units))
                                  .replace('/etc/opcbridge-quorum', str(quorum)))
                command = '''source "$1"
systemctl() { printf '%s\\n' "$*"; }
install_enrollment_service peer "$3" opcbridge 1 1
'''
                binary = directory / 'prefix/bin/opcbridge-redundancy-services'
                binary.parent.mkdir(parents=True)
                binary.write_text('#!/bin/sh\nexit 0\n')
                binary.chmod(0o755)
                result = subprocess.run(['bash', '-eu', '-c', command, 'check', str(script),
                                         str(ROOT / 'redundancy'), str(directory / 'prefix')],
                                        capture_output=True, text=True, check=True)
                self.assertTrue((units / 'opcbridge-lab-screen-sync.service').exists())
                self.assertEqual('restart opcbridge-lab-screen-sync.service' in result.stdout, enrolled)
                self.assertFalse((directory / 'prefix/lib/redundancy/accounts.py').exists())
                self.assertIn('opcbridge-redundancy-services', (units / 'opcbridge-enrollment.service').read_text())
                self.assertNotIn('/usr/bin/python', (units / 'opcbridge-enrollment.service').read_text())


if __name__ == '__main__':
    unittest.main()
