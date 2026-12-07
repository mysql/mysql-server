"""Check connection setup without a driver or a running server."""
import unittest
from unittest.mock import MagicMock, patch

import vector_fuzzer as vf


class OptimizerTests(unittest.TestCase):
    def check_session(self, optimizer, actual):
        args = vf.arguments(['--database', 'test', '--optimizer', optimizer])
        driver, journal = MagicMock(), MagicMock()

        def reply(sql, params=None):
            if sql.startswith('SELECT FIND_IN_SET'):
                return [(actual,)]
            if sql == 'SELECT CONNECTION_ID()':
                return [(17,)]
            return []

        with patch.dict('sys.modules', pymysql=driver), \
             patch.object(vf.Session, 'execute', side_effect=reply) as execute:
            if actual != (optimizer == 'hypergraph'):
                with self.assertRaisesRegex(RuntimeError, 'Requested optimizer'):
                    vf.Session(args, journal, 'reader')
            else:
                session = vf.Session(args, journal, 'reader')
                journal.event.assert_called_with('reader', 'connection', rows=[(17,)],
                                                 optimizer=optimizer)
                session.close()
            setting = 'on' if optimizer == 'hypergraph' else 'off'
            execute.assert_any_call("SET SESSION optimizer_switch='hypergraph_optimizer=" + setting + "'")
            driver.connect.return_value.close.assert_called_once()

    def test_each_optimizer_is_selected_and_verified(self):
        for optimizer in ['traditional', 'hypergraph']:
            with self.subTest(optimizer=optimizer):
                self.check_session(optimizer, optimizer == 'hypergraph')

    def test_ignored_setting_fails_instead_of_claiming_coverage(self):
        for optimizer in ['traditional', 'hypergraph']:
            with self.subTest(optimizer=optimizer):
                self.check_session(optimizer, optimizer != 'hypergraph')
