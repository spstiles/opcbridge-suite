import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'redundancy'))
import accounts
import activation
import enrollment


class AccountsTests(unittest.TestCase):
    def setup_root(self, root, active=True):
        (root / 'enrollment').mkdir()
        (root / 'enrollment/plan.json').write_text(json.dumps({
            'addresses': ['192.0.2.1', '192.0.2.2', '192.0.2.3', '192.0.2.50'],
            'hostnames': {'peer1': 'lmde1', 'peer2': 'lmde2', 'witness': 'lmde3'}}))
        if active:
            (root / 'enrollment/activation.json').write_text(json.dumps({
                'phase': 'enabled', 'shared_address': '192.0.2.50'}))

    def test_both_sources_configure_only_the_other_peer_and_verify_before_completion(self):
        for source in ('peer1', 'peer2'):
            with self.subTest(source=source), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                self.setup_root(root)
                events = []
                def action(peer, body):
                    events.append((peer, body['action']))
                    if body['action'] == 'summary':
                        return {'ok': True, 'users': 2, 'groups': 1, 'mode': 'local'}
                    return {'ok': True, 'cookie': 'private-cookie'}
                with patch.object(enrollment, 'ROOT', root), \
                     patch.object(activation, 'cluster_identity', return_value=('cluster', {'name': 'peer1', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'})), \
                     patch.object(accounts, 'peer_action', side_effect=lambda body: action('peer1', body)), \
                     patch.object(enrollment, 'paired_request', side_effect=lambda address, code, route, body, **kw: action('peer2', body)):
                    result = accounts.setup({'source': source, 'username': 'admin', 'password': 'secret', 'other_code': 'code'})
                target = 'peer2' if source == 'peer1' else 'peer1'
                self.assertIn((target, 'configure'), events)
                self.assertNotIn((source, 'configure'), events)
                self.assertEqual(events[-5:], [(source, 'verify'), (target, 'verify'),
                                              (source, 'logout'), (target, 'complete'), (source, 'complete')])
                self.assertTrue(result['shared_login_verified'])
                self.assertNotIn('cookie', result)
                self.assertNotIn('password', result)

    def test_preview_from_peer2_uses_peer1_pairing_channel_and_does_not_configure(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.setup_root(root)
            config = {'name': 'peer2', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'}
            with patch.object(enrollment, 'ROOT', root), \
                 patch.object(activation, 'cluster_identity', return_value=('cluster', config)), \
                 patch.object(accounts, 'peer_action', return_value={'ok': True, 'users': 2, 'mode': 'local'}) as local, \
                 patch.object(enrollment, 'paired_request', return_value={'ok': True, 'users': 3, 'mode': 'local'}) as remote:
                result = accounts.setup({'other_code': 'peer1-code'}, preview=True)
                self.assertEqual(result['servers']['peer1']['hostname'], 'lmde1')
                self.assertEqual(result['servers']['peer2']['users'], 2)
                self.assertEqual(remote.call_args.args[0:3], ('192.0.2.1', 'peer1-code', '/accounts-action'))
                self.assertEqual(local.call_args.args[0]['action'], 'summary')
                self.assertEqual(remote.call_count, 1)
                self.assertEqual(local.call_count, 1)

    def test_preview_recovers_acknowledgment_only_after_both_cores_accept_shared_login(self):
        for rejected in (False, True):
            with self.subTest(rejected=rejected), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                self.setup_root(root)
                config = {'name': 'peer1', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'}
                events = []
                def action(peer, body):
                    events.append((peer, body['action']))
                    if body['action'] == 'summary':
                        return {'ok': True, 'users': 2, 'mode': 'local' if peer == 'peer1' else 'central',
                                'central_url': '' if peer == 'peer1' else '192.0.2.1'}
                    if rejected and peer == 'peer2' and body['action'] == 'verify':
                        raise ValueError('Shared login rejected')
                    return {'ok': True}
                with patch.object(enrollment, 'ROOT', root), \
                     patch.object(activation, 'cluster_identity', return_value=('cluster', config)), \
                     patch.object(accounts, 'peer_action', side_effect=lambda body: action('peer1', body)), \
                     patch.object(enrollment, 'paired_request', side_effect=lambda address, code, route, body, **kw: action('peer2', body)):
                    result = accounts.setup({'other_code': 'code', 'cookie': 'OPCBRIDGE_ADMIN_TOKEN=r1-' + 'a' * 64}, preview=True)
                if rejected:
                    self.assertNotIn('accounts', result)
                    self.assertEqual(result['verification_error'], 'Shared login rejected')
                    self.assertFalse(any(action == 'complete' for _, action in events))
                else:
                    self.assertTrue(result['accounts']['shared_login_verified'])
                    self.assertEqual(events[-4:], [('peer1', 'verify'), ('peer2', 'verify'),
                                                  ('peer2', 'complete'), ('peer1', 'complete')])
                self.assertFalse(any(action in ('configure', 'login', 'logout') for _, action in events))

    def test_bad_source_credentials_never_configure_or_mark_complete(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.setup_root(root)
            events = []
            def action(body):
                events.append(body['action'])
                if body['action'] == 'source-check':
                    raise ValueError('Invalid username or password.')
                return {'ok': True, 'users': 1}
            with patch.object(enrollment, 'ROOT', root), \
                 patch.object(activation, 'cluster_identity', return_value=('cluster', {'name': 'peer1', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'})), \
                 patch.object(accounts, 'peer_action', side_effect=action), \
                 patch.object(enrollment, 'paired_request', return_value={'ok': True, 'users': 1}) as remote:
                with self.assertRaisesRegex(ValueError, 'password'):
                    accounts.setup({'source': 'peer1', 'username': 'admin', 'password': 'bad', 'other_code': 'code'})
                self.assertEqual(events, ['summary', 'source-check'])
                self.assertEqual(remote.call_count, 1)

    def test_failed_shared_verification_logs_out_and_never_marks_complete(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.setup_root(root)
            events = []
            def action(peer, body):
                events.append((peer, body['action']))
                if peer == 'peer2' and body['action'] == 'verify':
                    raise ValueError('Shared login rejected')
                return {'ok': True, 'users': 1, 'cookie': 'private-cookie'}
            with patch.object(enrollment, 'ROOT', root), \
                 patch.object(activation, 'cluster_identity', return_value=('cluster', {'name': 'peer1', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'})), \
                 patch.object(accounts, 'peer_action', side_effect=lambda body: action('peer1', body)), \
                 patch.object(enrollment, 'paired_request', side_effect=lambda address, code, route, body, **kw: action('peer2', body)):
                with self.assertRaisesRegex(ValueError, 'rejected'):
                    accounts.setup({'source': 'peer1', 'username': 'admin', 'password': 'secret', 'other_code': 'code'})
            self.assertEqual(events[-1], ('peer1', 'logout'))
            self.assertFalse(any(action == 'complete' for _, action in events))

    def test_completion_persists_only_nonsecret_cluster_status(self):
        config = {'name': 'peer2', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'enrollment').mkdir()
            with patch.object(enrollment, 'ROOT', root), \
                 patch.object(activation, 'cluster_identity', return_value=('cluster', config)):
                accounts.peer_action({'cluster_identity': 'cluster', 'action': 'complete', 'source': 'peer1',
                                      'shared_login_verified': True, 'username': 'admin', 'password': 'secret', 'cookie': 'private'})
            record = json.loads((root / 'enrollment/accounts.json').read_text())
            self.assertTrue(record['shared_login_verified'])
            self.assertEqual(record['source_address'], '192.0.2.1')
            self.assertFalse({'username', 'password', 'cookie'} & set(record))

    def test_peer_rejects_wrong_cluster_and_self_synchronization(self):
        config = {'name': 'peer1', 'initial-cluster': 'peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380'}
        with patch.object(activation, 'cluster_identity', return_value=('cluster', config)), \
             patch.object(accounts, 'local_action') as local:
            with self.assertRaisesRegex(ValueError, 'different cluster'):
                accounts.peer_action({'cluster_identity': 'wrong', 'action': 'summary'})
            with self.assertRaisesRegex(ValueError, 'itself'):
                accounts.peer_action({'cluster_identity': 'cluster', 'action': 'configure', 'source': 'peer1'})
            local.assert_not_called()


if __name__ == '__main__':
    unittest.main()
