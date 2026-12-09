#!/usr/bin/env python3
"""Give a Stratum V2 install persistent Noise key paths.

Without sv2_authority_key / sv2_static_key in the configuration the daemon keeps its
keys in the socket directory (/tmp/<name>/), which a reboot empties: the next start
generates a new authority key and every client that pinned the old public key stops
connecting.

This adds the two settings, pointing at a directory under the install directory, but
only for a setting that is absent. A value the operator already set is never touched,
and neither is an existing key file. The daemon creates missing key files itself
(mode 0600) on first start; this script only prepares the 0700 directory.

Exit status: 0 the key paths are configured (added now or already set); 3 the
configuration was left unchanged because it is not a parseable JSON object, so the
paths are NOT configured. Installers treat 3 as a warning, not a failure.

When a key from an earlier run still sits in the old default location it is copied,
never overwritten, to the new path so the public key clients pinned stays valid.
"""
import argparse
import json
import os
import pathlib
import pwd
import re
import stat
import sys

EXIT_CONF_UNCHANGED = 3
KEYS = (('sv2_authority_key', 'sv2_authority.key'), ('sv2_static_key', 'sv2_static.key'))
HEX_LINE = re.compile(rb'^[0-9a-fA-F]{64}$')


def usable_legacy_key(path, uid):
    """The daemon's own rules: a regular file owned by the service user, no group/other bits."""
    try:
        st = os.lstat(path)
    except OSError:
        return None
    if not stat.S_ISREG(st.st_mode) or (uid is not None and st.st_uid != uid) or st.st_mode & 0o077:
        print(f'Not copying {path}: it must be a regular file owned by the service user with mode 0600.',
              file=sys.stderr)
        return None
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
        with os.fdopen(fd, 'rb') as handle:
            data = handle.read(4096)
    except OSError:
        return None
    lines = [l.strip() for l in data.splitlines() if l.strip() and not l.lstrip().startswith(b'#')]
    if not any(HEX_LINE.match(l) for l in lines):
        return None
    return data, stat.S_IMODE(st.st_mode)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--conf', required=True)
    ap.add_argument('--key-dir', required=True, help='directory written into the configuration')
    ap.add_argument('--disk-dir', required=True, help='the same directory as seen by this process')
    ap.add_argument('--legacy-dir', default='')
    ap.add_argument('--owner', default='')
    args = ap.parse_args()

    conf = pathlib.Path(args.conf)
    try:
        config = json.loads(conf.read_text())
    except (OSError, ValueError):
        print(f'Not touching {conf}: it is missing or not valid JSON; set sv2_authority_key and '
              'sv2_static_key to a persistent directory by hand.', file=sys.stderr)
        return EXIT_CONF_UNCHANGED
    if not isinstance(config, dict):
        print(f'Not touching {conf}: it is not a JSON object.', file=sys.stderr)
        return EXIT_CONF_UNCHANGED

    missing = [(k, f) for k, f in KEYS if k not in config]
    if not missing:
        print('Stratum V2 key paths already configured; left unchanged.')
        return 0

    owner = pwd.getpwnam(args.owner) if args.owner else None
    uid, gid = (owner.pw_uid, owner.pw_gid) if owner else (-1, -1)

    key_dir = pathlib.Path(args.disk_dir)
    if key_dir.is_symlink():
        sys.exit(f'{key_dir} must not be a symlink')
    created = not key_dir.exists()
    key_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    if created:
        os.chmod(key_dir, 0o700)
        if owner and os.geteuid() == 0:
            os.chown(key_dir, uid, gid)

    for key, filename in missing:
        runtime = f"{args.key_dir.rstrip('/')}/{filename}"
        config[key] = runtime
        target = key_dir / filename
        legacy = pathlib.Path(args.legacy_dir) / filename if args.legacy_dir else None
        if legacy is None or target.exists() or target.is_symlink():
            continue
        found = usable_legacy_key(legacy, uid if uid >= 0 else os.geteuid())
        if not found:
            continue
        data, mode = found
        fd = os.open(target, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'wb') as out:
            out.write(data)
        os.chmod(target, mode)
        if owner and os.geteuid() == 0:
            os.chown(target, uid, gid)
        print(f'Kept the existing {key} by copying {legacy} to {runtime}.')

    # Replace atomically, keeping the file's mode and owner.
    st = conf.stat()
    tmp = conf.with_name(conf.name + '.sv2-tmp')
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'w') as out:
        out.write(json.dumps(config, indent=2) + '\n')
    os.chmod(tmp, stat.S_IMODE(st.st_mode))
    if os.geteuid() == 0:
        os.chown(tmp, st.st_uid, st.st_gid)
    os.replace(tmp, conf)
    print('Added persistent Stratum V2 key paths: ' + ', '.join(k for k, _ in missing) + '.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
