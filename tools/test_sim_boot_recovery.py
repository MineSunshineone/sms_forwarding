#!/usr/bin/env python3
"""在主机编译真实 SIM 状态解析、CFUN 恢复与 CGACT 去附着防护函数，回归 ML307A 开机读卡与恢复流程。"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'components/idf_modem/idf_modem.cpp').read_text(encoding='utf-8')


def function(name):
    start = source.rfind('\n', 0, source.index(name)) + 1
    return source[start:source.index('\n}', start) + 2]


struct_start = source.index('struct TickDeadline {')
tick_deadline = source[struct_start:source.index('\n};', struct_start) + 3]

parse_funcs = tick_deadline + '\n\n' + '\n\n'.join(function(name) for name in [
    'parse_long_token(',
    'line_containing(',
    'parse_sim_state_response(',
    'parse_cereg(',
    'parse_cfun(',
    'apply_configured_data_mode_once(',
])

recovery_funcs = '\n\n'.join(function(name) for name in [
    'sim_state_is_locked(',
    'ensure_modem_full_functionality(',
    'sim_rf_soft_reset(',
    'wait_sim_ready_at_startup(',
])

fixture = (ROOT / 'tests/sim_boot_recovery_test.cpp').read_text(encoding='utf-8')
fixture = fixture.replace('// @模组解析函数@', parse_funcs)
fixture = fixture.replace('// @启动恢复函数@', recovery_funcs)

with tempfile.TemporaryDirectory(prefix='sim-boot-recovery-') as temp:
    cpp, binary = Path(temp) / 'test.cpp', Path(temp) / 'test'
    cpp.write_text(fixture, encoding='utf-8')
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    str(cpp), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
