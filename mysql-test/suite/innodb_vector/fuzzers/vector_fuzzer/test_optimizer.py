"""Check connection setup without a driver or a running server."""
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import MagicMock, patch

import vector_fuzzer as vf


class OptimizerTests(unittest.TestCase):
    def check_session(self, optimizer, actual):
        args = vf.normalize(vf.parser().parse_args(['run', '--optimizer', optimizer]))
        harness = SimpleNamespace(args=args, out=Path('.'), events=None, password='')
        driver, journal = MagicMock(), MagicMock()
        with patch.dict('sys.modules', pymysql=driver), \
             patch.object(vf, 'Journal', return_value=journal), \
             patch.object(vf.Session, 'execute') as execute, \
             patch.object(vf.Session, 'query', side_effect=[[(actual,)], [(17,)]]):
            if actual != (optimizer == 'hypergraph'):
                with self.assertRaisesRegex(RuntimeError, 'Requested optimizer'):
                    vf.Session(harness, 'reader')
            else:
                session = vf.Session(harness, 'reader')
                journal.write.assert_called_with('connection', server_connection_id=17,
                                                 optimizer=optimizer)
                session.close()
            setting = 'on' if optimizer == 'hypergraph' else 'off'
            execute.assert_any_call("SET SESSION optimizer_switch='hypergraph_optimizer=" + setting + "'")
            driver.connect.return_value.close.assert_called_once()
            journal.close.assert_called_once()

    def test_each_optimizer_is_selected_and_verified(self):
        for optimizer in ['traditional', 'hypergraph']:
            with self.subTest(optimizer=optimizer):
                self.check_session(optimizer, optimizer == 'hypergraph')

    def test_ignored_setting_fails_instead_of_claiming_coverage(self):
        for optimizer in ['traditional', 'hypergraph']:
            with self.subTest(optimizer=optimizer):
                self.check_session(optimizer, optimizer != 'hypergraph')
