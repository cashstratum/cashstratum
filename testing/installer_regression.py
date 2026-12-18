#!/usr/bin/env python3
"""Non-root installer fixtures: real scripts, local RPC, disposable source/artifacts."""
import base64
import http.server
import json
import os
import pathlib
import pwd
import shlex
import subprocess
import tempfile
import threading
import unittest

REPO = pathlib.Path(__file__).resolve().parents[1]
ADDRESS = 'bchreg:qpm2qsznhks23z7629mms6s4cwef74vcwvgpseywxy'

class InstallerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='cashstratum-installer-test-')
        self.addCleanup(self.tmp.cleanup)
        self.root = pathlib.Path(self.tmp.name).resolve()/'with spaces'
        self.root.mkdir()
        self.source = self.root / 'source'
        (self.source / 'src').mkdir(parents=True)
        for name in ('autogen.sh', 'configure', 'src/ckpool', 'src/ckpmsg', 'src/notifier'):
            p = self.source / name
            p.write_text('#!/bin/sh\nexit 0\n')
            p.chmod(0o755)
        (self.source / 'Makefile').write_text('all:\n\t@true\n')
        self.commands = self.root / 'commands'
        self.commands.mkdir()
        for name in ('autoconf', 'automake', 'pkg-config'):
            executable = self.commands/name
            executable.write_text('#!/bin/sh\nexit 0\n'); executable.chmod(0o755)
        self.stage = self.root / 'stage'
        self.stage.mkdir()
        self.node_brand = '/Bitcoin Cash Node:29.2.0/'
        self.address_valid = True
        owner = self
        class RPC(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                if self.headers.get('Authorization') != 'Basic '+base64.b64encode(b'fixture:private-fixture').decode():
                    self.send_error(401); return
                data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                result = {'getnetworkinfo': {'subversion': owner.node_brand},
                          'getblockchaininfo': {'chain': 'regtest'},
                          'validateaddress': {'isvalid': owner.address_valid},
                          'getblocktemplate': {'height': 101}}[data['method']]
                body = json.dumps({'result': result, 'error': None}).encode()
                self.send_response(200); self.end_headers(); self.wfile.write(body)
            def log_message(self, *args): pass
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), RPC)
        thread = threading.Thread(target=self.server.serve_forever, daemon=True); thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def run_solo(self, rpc_url=None, extra=()):
        env = os.environ.copy(); env['CASHSTRATUM_RPC_PASSWORD'] = 'private-fixture'
        env['PATH'] = str(self.commands)+os.pathsep+env['PATH']
        return subprocess.run(['bash', str(REPO/'scripts/install-cashstratum-solo.sh'),
            '--source-dir', str(self.source), '--destdir', str(self.stage), '--no-start',
            '--user', pwd.getpwuid(os.getuid()).pw_name, '--rpc-user', 'fixture',
            '--rpc-url', rpc_url or f'127.0.0.1:{self.server.server_port}', '--address', ADDRESS, *extra],
            env=env, text=True, capture_output=True)

    def test_fresh_and_rerun_preserve_config_and_legacy_evidence(self):
        legacy = self.stage/'opt/ckpool/logs'; legacy.mkdir(parents=True)
        evidence = legacy/'solve.log'; evidence.write_text('historical solve\n')
        first = self.run_solo(); self.assertEqual(first.returncode, 0, first.stderr)
        target = self.stage/'opt/cashstratum'
        config = target/'cashstratum.conf'
        original = config.read_bytes()
        self.assertEqual(json.loads(original)['bchaddress'], ADDRESS)
        self.assertEqual(config.stat().st_mode & 0o777, 0o600)
        unit = (self.stage/'etc/systemd/system/cashstratum.service').read_text()
        self.assertIn('-n cashstratum -B -L', unit)
        self.assertNotIn('PrivateTmp=true', unit)
        self.assertFalse((target/'ckpool').exists())
        data = json.loads(original); data['poolfee'] = 1.25
        config.write_text(json.dumps(data, indent=4)+'\n'); original = config.read_bytes()
        second = self.run_solo(); self.assertEqual(second.returncode, 0, second.stderr)
        self.assertEqual(config.read_bytes(), original)
        self.assertEqual(evidence.read_text(), 'historical solve\n')
        self.assertNotIn('private-fixture', first.stdout+first.stderr+second.stdout+second.stderr)

    def test_failed_build_leaves_installed_binary_untouched(self):
        first = self.run_solo(); self.assertEqual(first.returncode, 0, first.stderr)
        binary = self.stage/'opt/cashstratum/cashstratum'
        binary.write_bytes(b'previous working binary')
        (self.source/'Makefile').write_text('all:\n\t@false\n')
        result = self.run_solo()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(binary.read_bytes(), b'previous working binary')

    def fake_configure(self, summary_yes=True):
        """Make the fixture configure log its flags and print the SV2 summary line."""
        log = self.root/'configure-args'
        script = self.source/'configure'
        state = 'yes' if summary_yes else 'no'
        script.write_text('#!/bin/sh\necho "$*" > "%s"\n'
                          'echo "  SV2 (Stratum V2).....: %s"\nexit 0\n' % (log, state))
        script.chmod(0o755)
        return log

    def add_secp(self):
        include = self.source/'src/secp256k1/include'; include.mkdir(parents=True)
        (include/'secp256k1_ellswift.h').write_text('')

    def test_solo_default_build_disables_sv2(self):
        log = self.fake_configure()
        result = self.run_solo(); self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(log.read_text().strip(), '--disable-sv2')
        self.assertFalse((self.stage/'opt/cashstratum/.sv2-build').exists())

    def test_solo_sv2_flag_enables_sv2_and_is_remembered(self):
        log = self.fake_configure(); self.add_secp()
        result = self.run_solo(extra=['--sv2']); self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(log.read_text().strip(), '--enable-sv2')
        self.assertTrue((self.stage/'opt/cashstratum/.sv2-build').exists())
        # A rerun without the flag keeps SV2; --disable-sv2 opts back out.
        again = self.run_solo(); self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(log.read_text().strip(), '--enable-sv2')
        self.assertIn('Previous install was built with Stratum V2', again.stdout)
        off = self.run_solo(extra=['--disable-sv2']); self.assertEqual(off.returncode, 0, off.stderr)
        self.assertEqual(log.read_text().strip(), '--disable-sv2')
        self.assertFalse((self.stage/'opt/cashstratum/.sv2-build').exists())

    def sv2_conf(self):
        return self.stage/'opt/cashstratum/cashstratum.conf'

    def test_solo_sv2_persists_key_paths_under_install_dir(self):
        self.fake_configure(); self.add_secp()
        result = self.run_solo(extra=['--sv2']); self.assertEqual(result.returncode, 0, result.stderr)
        config = json.loads(self.sv2_conf().read_text())
        self.assertEqual(config['sv2_authority_key'], '/opt/cashstratum/sv2/sv2_authority.key')
        self.assertEqual(config['sv2_static_key'], '/opt/cashstratum/sv2/sv2_static.key')
        keydir = self.stage/'opt/cashstratum/sv2'
        self.assertEqual(keydir.stat().st_mode & 0o777, 0o700)
        self.assertEqual(list(keydir.iterdir()), [])  # the daemon creates the files
        self.assertEqual(self.sv2_conf().stat().st_mode & 0o777, 0o600)
        # A rerun is a no-op on the configuration.
        before = self.sv2_conf().read_bytes()
        again = self.run_solo(); self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(self.sv2_conf().read_bytes(), before)

    def test_solo_sv2_keeps_operator_key_settings(self):
        first = self.run_solo(); self.assertEqual(first.returncode, 0, first.stderr)
        data = json.loads(self.sv2_conf().read_text())
        data['sv2_authority_key'] = '/etc/cashstratum/authority.key'
        self.sv2_conf().write_text(json.dumps(data, indent=4)+'\n')
        self.fake_configure(); self.add_secp()
        result = self.run_solo(extra=['--sv2']); self.assertEqual(result.returncode, 0, result.stderr)
        config = json.loads(self.sv2_conf().read_text())
        self.assertEqual(config['sv2_authority_key'], '/etc/cashstratum/authority.key')
        self.assertEqual(config['sv2_static_key'], '/opt/cashstratum/sv2/sv2_static.key')
        # Both set by the operator: the file is not rewritten at all.
        config['sv2_static_key'] = '/etc/cashstratum/static.key'
        self.sv2_conf().write_text(json.dumps(config, indent=4)+'\n')
        original = self.sv2_conf().read_bytes()
        again = self.run_solo(); self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(self.sv2_conf().read_bytes(), original)

    def test_solo_sv2_never_touches_existing_key_files(self):
        first = self.run_solo(); self.assertEqual(first.returncode, 0, first.stderr)
        keydir = self.stage/'opt/cashstratum/sv2'; keydir.mkdir()
        keyfile = keydir/'sv2_authority.key'; keyfile.write_text('# existing\n'+'ab'*32+'\n')
        keyfile.chmod(0o600)
        self.fake_configure(); self.add_secp()
        result = self.run_solo(extra=['--sv2']); self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(keyfile.read_text(), '# existing\n'+'ab'*32+'\n')
        self.assertEqual(keyfile.stat().st_mode & 0o777, 0o600)

    def test_non_sv2_install_adds_no_key_settings(self):
        result = self.run_solo(); self.assertEqual(result.returncode, 0, result.stderr)
        config = json.loads(self.sv2_conf().read_text())
        self.assertNotIn('sv2_authority_key', config); self.assertNotIn('sv2_static_key', config)
        self.assertFalse((self.stage/'opt/cashstratum/sv2').exists())

    def persist(self, conf, legacy=''):
        keydir = self.root/'keys'
        return subprocess.run(['python3', str(REPO/'scripts/sv2-persist-keys.py'), '--conf', str(conf),
            '--key-dir', '/srv/cs/sv2', '--disk-dir', str(keydir), '--legacy-dir', legacy],
            text=True, capture_output=True), keydir

    def test_sv2_key_helper_copies_legacy_keys_without_overwriting(self):
        legacy = self.root/'legacy'; legacy.mkdir()
        for name, digit in (('sv2_authority.key', 'a'), ('sv2_static.key', 'b')):
            (legacy/name).write_text('# key\n'+digit*64+'\n'); (legacy/name).chmod(0o600)
        conf = self.root/'helper.conf'; conf.write_text('{"serverurl": ["0.0.0.0:3333"]}\n'); conf.chmod(0o640)
        keydir = self.root/'keys'; keydir.mkdir(); (keydir/'sv2_static.key').write_text('# keep\n'+'c'*64+'\n')
        (keydir/'sv2_static.key').chmod(0o600)
        result, _ = self.persist(conf, str(legacy)); self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((keydir/'sv2_authority.key').read_text(), '# key\n'+'a'*64+'\n')
        self.assertEqual((keydir/'sv2_authority.key').stat().st_mode & 0o777, 0o600)
        self.assertEqual((keydir/'sv2_static.key').read_text(), '# keep\n'+'c'*64+'\n')
        self.assertEqual(conf.stat().st_mode & 0o777, 0o640)
        self.assertEqual(json.loads(conf.read_text())['sv2_authority_key'], '/srv/cs/sv2/sv2_authority.key')

    def test_sv2_key_helper_refuses_unsafe_legacy_keys_and_bad_configs(self):
        legacy = self.root/'legacy'; legacy.mkdir()
        (legacy/'sv2_authority.key').write_text('d'*64+'\n'); (legacy/'sv2_authority.key').chmod(0o644)
        conf = self.root/'helper.conf'; conf.write_text('{}\n')
        result, keydir = self.persist(conf, str(legacy)); self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((keydir/'sv2_authority.key').exists())
        broken = self.root/'broken.conf'; broken.write_text('not json')
        result, _ = self.persist(broken); self.assertEqual(result.returncode, 3)
        self.assertEqual(broken.read_text(), 'not json')
        trailing = self.root/'trailing.conf'; trailing.write_text('{}\ntrailing text\n')
        result, _ = self.persist(trailing); self.assertEqual(result.returncode, 3)
        self.assertEqual(trailing.read_text(), '{}\ntrailing text\n')
        scalar = self.root/'scalar.conf'; scalar.write_text('[1]\n')
        result, _ = self.persist(scalar); self.assertEqual(result.returncode, 3)
        done = self.root/'done.conf'
        done.write_text('{"sv2_authority_key": "/a", "sv2_static_key": "/b"}\n')
        result, _ = self.persist(done); self.assertEqual(result.returncode, 0)

    def test_solo_sv2_unparseable_conf_warns_and_does_not_claim_persistence(self):
        # The solo installer validates the configuration as JSON before this point,
        # so a conf the helper cannot parse is only reachable by running the block
        # itself: extract it and the closing summary and run them under set -e.
        text = (REPO/'scripts/install-cashstratum-solo.sh').read_text()
        start = text.index('KEYS_PERSISTED=false')
        block = text[start:text.index('\nfi\nif [[ -f "$WORK_DIR/source/clean-old-blocks.sh"', start)+4]
        block = block.replace('${BASH_SOURCE[0]}', str(REPO/'scripts/install-cashstratum-solo.sh'))
        summary = text[text.index('if [[ "${BUILD_SV2:-false}" == true ]]; then\n    if [[ "$KEYS_PERSISTED"'):text.index("printf 'Optional Go API")]
        target = self.root/'solo-target'; target.mkdir()
        def run(conf_text):
            (target/'cashstratum.conf').write_text(conf_text)
            script = (f'set -euo pipefail\nBUILD_SV2=true\nDESTDIR=/x\nWORK_DIR={shlex.quote(str(REPO))}/nonexistent\n'
                      f'TARGET={shlex.quote(str(target))}\nINSTALL_DIR=/opt/cashstratum\nSERVICE_USER={pwd.getpwuid(os.getuid()).pw_name}\n'
                      f'{block}\n{summary}')
            return subprocess.run(['bash', '-c', script], text=True, capture_output=True)
        bad = run('{}\ntrailing text\n'); self.assertEqual(bad.returncode, 0, bad.stderr)
        self.assertIn('NOT added', bad.stderr)
        self.assertNotIn('Noise keys persist', bad.stdout); self.assertIn('NOT configured', bad.stdout)
        self.assertEqual((target/'cashstratum.conf').read_text(), '{}\ntrailing text\n')
        good = run('{}\n'); self.assertEqual(good.returncode, 0, good.stderr)
        self.assertIn('Noise keys persist', good.stdout)

    def test_general_installer_sv2_key_block_handles_helper_exit_codes(self):
        # The installer is interactive, so run the exact block it uses under set -e.
        text = (REPO/'install-cashstratum.sh').read_text()
        start = text.index('if [[ "$BUILD_SV2" == true ]]; then\n    persist_rc=0')
        block = text[start:text.index('\nfi\n', start)+4]
        install = self.root/'general'; install.mkdir()
        def run(conf_text):
            (install/'cashstratum.conf').write_text(conf_text)
            script = f'set -euo pipefail\nYELLOW=""; NC=""\nBUILD_SV2=true\nCURRENT_DIR={shlex.quote(str(REPO))}\nINSTALL_DIR={shlex.quote(str(install))}\n{block}\necho reached-end\n'
            return subprocess.run(['bash', '-c', script], text=True, capture_output=True)
        ok = run('{"serverurl": ["0.0.0.0:3333"]}\n'); self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn('reached-end', ok.stdout)
        config = json.loads((install/'cashstratum.conf').read_text())
        self.assertEqual(config['sv2_authority_key'], f'{install}/sv2/sv2_authority.key')
        bad = run('{}\ntrailing text\n'); self.assertEqual(bad.returncode, 0, bad.stderr)
        self.assertIn('reached-end', bad.stdout); self.assertIn('NOT added', bad.stdout)
        self.assertEqual((install/'cashstratum.conf').read_text(), '{}\ntrailing text\n')

    def test_solo_sv2_fails_unless_summary_reports_yes(self):
        self.fake_configure(summary_yes=False); self.add_secp()
        result = self.run_solo(extra=['--sv2'])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('did not enable it', result.stderr)
        self.assertFalse((self.stage/'opt/cashstratum/cashstratum').exists())

    def test_solo_sv2_fails_without_secp256k1_sources(self):
        self.fake_configure()
        result = self.run_solo(extra=['--sv2'])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('src/secp256k1', result.stderr)

    def test_general_installer_pins_sv2_choice(self):
        installer = (REPO/'install-cashstratum.sh').read_text()
        self.assertIn('./configure --prefix="$INSTALL_DIR/build" --disable-sv2', installer)
        self.assertIn('--enable-sv2 >"$CONFIGURE_OUT"', installer)
        self.assertIn("grep -Fq 'SV2 (Stratum V2).....: yes'", installer)
        proxy = (REPO/'scripts/install-csproxy.sh').read_text()
        self.assertIn('./configure --disable-sv2', proxy)
        self.assertNotIn('--sv2', proxy)
        self.assertNotIn('sv2-persist-keys', proxy)
        self.assertIn('sv2-persist-keys.py', installer)

    def test_bitcoin_core_rejected_before_install(self):
        self.node_brand = '/Satoshi:31.1.0/'
        result = self.run_solo()
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.stage/'opt/cashstratum').exists())

    def test_invalid_payout_rejected_before_install(self):
        self.address_valid = False
        result = self.run_solo()
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.stage/'opt/cashstratum').exists())

    def test_solo_rejects_unsupported_rpc_urls_before_install(self):
        host = f'127.0.0.1:{self.server.server_port}'
        for url in ('https://'+host, 'http://'+host+'/', host+'/wallet/pool',
                    host+'?query=1', host+'#fragment', 'http://user:pass@'+host,
                    host+'?', host+'#', 'http://127.0.0.1', 'http://'+host+'\n'):
            with self.subTest(url=url):
                result = self.run_solo(url)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse((self.stage/'opt/cashstratum').exists())

    def test_solo_rejects_unsupported_existing_fallback_rpc(self):
        self.assertEqual(self.run_solo().returncode, 0)
        target = self.stage/'opt/cashstratum'
        config = target/'cashstratum.conf'
        data = json.loads(config.read_text())
        data['btcd'].append(dict(data['btcd'][0], url='https://127.0.0.1:8332'))
        config.write_text(json.dumps(data))
        before = config.read_bytes()
        (target/'cashstratum').write_bytes(b'previous working executable')
        result = self.run_solo()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(config.read_bytes(), before)
        self.assertEqual((target/'cashstratum').read_bytes(), b'previous working executable')

    def test_proxy_eof_before_inputs_never_stops_service(self):
        source = (REPO/'scripts/install-csproxy.sh').read_text()
        start = source.index('# Prompt for upstream pools')
        end = source.index('# Prepare private configuration', start)
        script = 'systemctl() { echo UNEXPECTED_SERVICE_CHANGE; };\n'+source[start:end]
        result = subprocess.run(['bash', '-e', '-c', script], stdin=subprocess.DEVNULL,
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('UNEXPECTED_SERVICE_CHANGE', result.stdout)
        self.assertGreater(source.index('systemctl stop csproxy; fi'), end)

    def proxy_transaction(self, fail_start=False):
        source = (REPO/'scripts/install-csproxy.sh').read_text()
        build = self.root/'proxy-build'; build.mkdir()
        (build/'csproxy.conf').write_text('{"private":"new secret"}\n')
        (build/'csproxy.service').write_text('new service\n')
        conf = self.root/'config/csproxy.conf'; conf.parent.mkdir()
        conf.write_text('old private config\n'); conf.chmod(0o600)
        unit = self.root/'csproxy.service'; unit.write_text('old unit\n')
        binary = self.root/'bin/csproxy'; binary.parent.mkdir()
        old_binary = binary.parent/'ckpool'; old_binary.write_text('old binary\n')
        binary.symlink_to('ckpool')
        trace = self.root/'systemctl-trace'
        logs = self.root/'logs'; logs.mkdir(); logs.chmod(0o750)
        env = os.environ.copy()
        env.update(BUILD_DIR=str(build), SRC_DIR=str(self.source), CONF_DIR=str(conf.parent),
                   CONF_FILE=str(conf), LOG_DIR=str(self.root/'logs'), SERVICE_FILE=str(unit),
                   service_user=pwd.getpwuid(os.getuid()).pw_name, TRACE=str(trace),
                   FAIL_START='yes' if fail_start else 'no', FAILED=str(self.root/'failed-once'))
        start = source.index('# Keep a rollback copy')
        end = source.index('\necho\necho "Installation complete!', start)
        transaction = source[start:end].replace('BINARY_FILE=/usr/local/bin/csproxy',
                                                'BINARY_FILE="$TEST_BINARY"')
        env['TEST_BINARY'] = str(binary)
        stubs = '''
systemctl() {
    echo "$*" >> "$TRACE"
    if [[ "$1" == start && "$FAIL_START" == yes && ! -e "$FAILED" ]]; then
        touch "$FAILED"; return 1
    fi
    return 0
}
sleep() { :; }
chown() {
    command chown "$@"
    # Simulate an account-change side effect on directory permissions too.
    if [[ "${*: -1}" == "$LOG_DIR" ]]; then chmod 700 "$LOG_DIR"; fi
}
'''
        result = subprocess.run(['bash', '-e', '-c', stubs+transaction],
                                env=env, text=True, capture_output=True)
        return result, binary, conf, unit, trace

    def test_proxy_atomic_private_config_and_dedicated_binary(self):
        result, binary, conf, unit, trace = self.proxy_transaction()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(conf.stat().st_mode & 0o777, 0o600)
        self.assertFalse(binary.is_symlink())
        self.assertEqual((binary.parent/'ckpool').read_text(), 'old binary\n')
        self.assertIn('new secret', conf.read_text())
        self.assertIn('start csproxy', trace.read_text())

    def test_proxy_failed_activation_restores_artifacts_and_running_state(self):
        result, binary, conf, unit, trace = self.proxy_transaction(fail_start=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(binary.is_symlink())
        self.assertEqual(os.readlink(binary), 'ckpool')
        self.assertEqual(conf.read_text(), 'old private config\n')
        self.assertEqual(unit.read_text(), 'old unit\n')
        self.assertEqual(conf.stat().st_mode & 0o777, 0o600)
        self.assertEqual(trace.read_text().count('start csproxy'), 2)
        self.assertIn('enable csproxy', trace.read_text())
        metadata = (self.root/'logs').stat()
        self.assertEqual(metadata.st_mode & 0o777, 0o750)
        self.assertEqual(metadata.st_uid, os.getuid())
        self.assertEqual(metadata.st_gid, self.root.stat().st_gid)

    def solo_transaction(self, fail_activation):
        """Run the solo installer's install+activate transaction against stubs.

        Mirrors proxy_transaction: executes the real script slices (rollback
        handler + install transaction) so the failure path is exercised as
        shipped, not re-implemented in the test.
        """
        source = (REPO/'scripts/install-cashstratum-solo.sh').read_text()
        handler_start = source.index('# Set once the previous binaries have been saved')
        handler = source[handler_start:source.index('trap cleanup EXIT', handler_start)+len('trap cleanup EXIT')]
        body_start = source.index('# Save the binaries we are about to replace')
        # Include the `rollback_needed=false` disarm, otherwise the EXIT trap
        # correctly rolls back a successful install and the slice misreports.
        body = source[body_start:source.index("printf 'CashStratum installed at", body_start)]

        work = self.root/'work'; (work/'source/src').mkdir(parents=True)
        for name in ('ckpool', 'ckpmsg', 'notifier'):
            binary = work/'source/src'/name
            binary.write_text('new %s\n' % name); binary.chmod(0o755)
        target = self.root/'opt-cashstratum'; target.mkdir()
        # The install we must be able to get back to.
        for name in ('cashstratum', 'ckpmsg', 'notifier'):
            previous = target/name
            previous.write_text('old %s\n' % name); previous.chmod(0o755)
        (target/'cashstratum.conf').write_text('old config\n')
        systemd = self.root/'systemd'; systemd.mkdir()
        trace = self.root/'solo-systemctl-trace'
        env = os.environ.copy()
        env.update(WORK_DIR=str(work), TARGET=str(target), DESTDIR='', START='true',
                   INSTALL_DIR=str(target), SYSTEMD_DIR=str(systemd), TRACE=str(trace),
                   SERVICE_USER=pwd.getpwuid(os.getuid()).pw_name,
                   SEEN_ACTIVE=str(self.root/'seen-active'),
                   FAIL_ACTIVATION='yes' if fail_activation else 'no')
        stubs = '''
systemctl() {
    echo "$*" >> "$TRACE"
    if [[ "$1" == is-active ]]; then
        # First call detects the pre-existing running pool; the second is the
        # post-restart health check that we make fail.
        if [[ -e "$SEEN_ACTIVE" && "$FAIL_ACTIVATION" == yes ]]; then return 1; fi
        touch "$SEEN_ACTIVE"; return 0
    fi
    return 0
}
sleep() { :; }
'''
        result = subprocess.run(['bash', '-euo', 'pipefail', '-c', stubs+handler+'\n'+body],
                                env=env, text=True, capture_output=True)
        return result, target, trace

    def test_solo_failed_activation_restores_previous_binaries(self):
        result, target, trace = self.solo_transaction(fail_activation=True)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        # Every replaced binary is back to the version that was running.
        for name in ('cashstratum', 'ckpmsg', 'notifier'):
            self.assertEqual((target/name).read_text(), 'old %s\n' % name,
                             '%s was not restored' % name)
        # The pool that was stopped is started again.
        self.assertIn('start cashstratum.service', trace.read_text())
        self.assertIn('previous binaries and service state restored', result.stderr)
        # The operator is told how to see why it failed.
        self.assertIn('journalctl -u cashstratum', result.stderr)

    def test_solo_successful_activation_keeps_new_binaries(self):
        result, target, trace = self.solo_transaction(fail_activation=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((target/'cashstratum').read_text(), 'new ckpool\n')
        self.assertEqual((target/'ckpmsg').read_text(), 'new ckpmsg\n')
        self.assertNotIn('restored', result.stderr)
        # An existing configuration is never overwritten by a reinstall.
        self.assertEqual((target/'cashstratum.conf').read_text(), 'old config\n')

    def test_launcher_resolves_its_own_directory_and_runtime_argument(self):
        source = (REPO/'install-cashstratum.sh').read_text()
        start = source.index('cat > "$INSTALL_DIR/start-cashstratum.sh"')
        end = source.index('chmod +x "$INSTALL_DIR/start-cashstratum.sh"', start)
        env = os.environ.copy(); env['INSTALL_DIR'] = str(self.root)
        subprocess.run(['bash', '-c', source[start:end]], env=env, check=True)
        daemon = self.root/'cashstratum'
        daemon.write_text('#!/bin/sh\nprintf "%s\\n" "$PWD" "$@"\n'); daemon.chmod(0o755)
        result = subprocess.run(['bash', str(self.root/'start-cashstratum.sh'), 'custom.conf'],
            cwd='/', text=True, capture_output=True, check=True)
        self.assertIn(str(self.root)+'\n-c\ncustom.conf\n-n\ncashstratum\n-L\n-B\n', result.stdout)

    def test_proxy_rejects_sv2_scheme_and_escapes_json(self):
        source = (REPO/'scripts/install-csproxy.sh').read_text()
        start = source.index('parse_pool_url() {')
        end = source.index('\n}', start)+2
        parse = source[start:end]
        start = source.index('    if [[ "$PARSED_SV2" == true')
        end = source.index('    if ! test_pool', start)
        reject = source[start:end]
        script = parse+'\nfor pool_url in "$@"; do\nparse_pool_url "$pool_url" || exit 1\n'+reject+'echo ACCEPTED\ndone\n'
        result = subprocess.run(['bash', '-c', script, 'test',
            'stratum2+tcp://localhost:3333', 'localhost:3333/KEY',
            'stratum+tcp://localhost:3333'], text=True, capture_output=True, check=True)
        self.assertEqual(result.stdout.count('ACCEPTED'), 1)
        self.assertEqual(result.stdout.count('Stratum V1 only'), 2)
        start = source.index('json_escape() {'); end = source.index('\n}', start)+2
        value = 'worker"\\tab\tline\n'
        result = subprocess.run(['bash', '-c', source[start:end]+'\njson_escape "$1"',
            'test', value], text=True, capture_output=True, check=True)
        self.assertEqual(json.loads('"'+result.stdout.rstrip('\n')+'"'), value)

    def test_interactive_fresh_config_escapes_credentials(self):
        source = (REPO/'install-cashstratum.sh').read_text()
        start = source.index('# Preserve configured nodes')
        end = source.index('# Create start script', start)
        env = os.environ.copy(); env['INSTALL_DIR'] = str(self.root)
        password = 'quote"and\\slash'
        result = subprocess.run(['bash', '-e', '-c', source[start:end]], env=env,
            input='127.0.0.1:8332\noperator\n'+password+'\nbitcoincash:qexample\n',
            text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads((self.root/'cashstratum.conf').read_text())
        self.assertEqual(data['btcd'][0]['pass'], password)
        self.assertEqual(data['poolfee'], 0)
        self.assertNotIn(password, result.stdout+result.stderr)

    def test_interactive_config_is_private_during_first_write(self):
        source = (REPO/'install-cashstratum.sh').read_text()
        start = source.index('# Preserve configured nodes')
        end = source.index('# Create start script', start)
        recorder = self.root/'recording-cat.py'
        recorder.write_text('import os,pathlib,shutil,sys\n'
                            'pathlib.Path(os.environ["MODE_OUTPUT"]).write_text(oct(os.fstat(1).st_mode & 0o777))\n'
                            'shutil.copyfileobj(sys.stdin,sys.stdout)\n')
        env = dict(os.environ, INSTALL_DIR=str(self.root), RECORDING_CAT=str(recorder),
                   MODE_OUTPUT=str(self.root/'creation-mode'))
        prefix = 'umask 022; cat() { python3 "$RECORDING_CAT"; };\n'
        result = subprocess.run(['bash', '-e', '-c', prefix+source[start:end]], env=env,
            input='127.0.0.1:8332\noperator\nsecret-fixture\nbitcoincash:qexample\n',
            text=True,capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.root/'creation-mode').read_text(), '0o600')

    def test_interactive_installer_preserves_existing_config(self):
        source = (REPO/'install-cashstratum.sh').read_text()
        start = source.index('# Preserve configured nodes')
        end = source.index('# Create start script', start)
        config = self.root/'cashstratum.conf'; config.write_text('operator owned bytes\n')
        env = os.environ.copy(); env['INSTALL_DIR'] = str(self.root)
        result = subprocess.run(['bash', '-e', '-c', source[start:end]], env=env,
                                stdin=subprocess.DEVNULL, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(config.read_text(), 'operator owned bytes\n')

    def test_cashtop_is_downloaded_pinned_verified_and_linked_for_the_operator(self):
        installer = (REPO/'install-cashstratum.sh').read_text()
        post = (REPO/'post-install.sh').read_text()
        self.assertNotIn('cmd/cashtop', installer)
        self.assertIn('CASHTOP_VERSION="${CASHTOP_VERSION:-2.0.0}"', installer)
        self.assertIn('https://github.com/cashstratum/cashtop/releases/download/v${CASHTOP_VERSION}', installer)
        self.assertIn('asset="cashtop_${CASHTOP_VERSION}_${os}_${arch}.tar.gz"', installer)
        # Checksum is verified before extraction, and the binary lands where post-install links it.
        self.assertLess(installer.index('sha256sum "$tmp/$asset"'), installer.index('tar -xzf "$tmp/$asset"'))
        self.assertIn('install -m 0755 "$tmp/cashtop" "$API_DIR/cashtop"', installer)
        self.assertIn('cashtop download failed - continuing without it', installer)
        self.assertLess(installer.index('install_cashtop; then'), installer.index('Installation Complete'))
        self.assertNotIn('cashtop-index.service', installer)
        # post-install.sh only links the existing binary; it never builds or runs a unit.
        self.assertIn('if [ -x "$API_DIR/cashtop" ]; then', post)
        self.assertIn('USER_CASHTOP="/home/$ACTUAL_USER/cashtop"', post)
        self.assertIn('ln -sfn "$API_DIR/cashtop" "$USER_CASHTOP"', post)
        self.assertIn('PATH_CASHTOP="/usr/local/bin/cashtop"', post)
        self.assertIn('if [ -L "$PATH_CASHTOP" ] || ! [ -e "$PATH_CASHTOP" ]; then', post)
        self.assertIn('ln -sfn "$API_DIR/cashtop" "$PATH_CASHTOP"', post)
        self.assertIn('chown -h "$ACTUAL_USER:$ACTUAL_USER" "$USER_CASHTOP"', post)
        self.assertNotIn('cashtop.service', post)

if __name__ == '__main__': unittest.main(verbosity=2)
