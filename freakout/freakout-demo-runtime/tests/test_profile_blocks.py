import unittest
from native.profile_blocks import instrument


class TraceSites(unittest.TestCase):
    def test_direct_and_indirect_targets(self):
        src = '''#include "cpu.h"
push32(c, 0x00401000u); FO_DIRECT(L_00401230, 0x00401230u);
push32(c, 0x00401003u); dispatch(c, _ct);
push32(c, 0x00401008u); dispatch(c, 0x00402345u);
c->eip = rd32(c->esp);
dispatch(c, 0x00402345u);
'''
        result, calls, returns = instrument(src)
        self.assertEqual((calls, returns), (3, 1))
        self.assertIn('fo_trace_call(_ct, c->esp); dispatch(c, _ct)', result)
        self.assertIn('fo_trace_call(0x00401230u, c->esp); FO_DIRECT', result)
        self.assertIn('fo_trace_return(c->esp);\n    c->eip', result)
        self.assertRaises(ValueError, instrument, result)
