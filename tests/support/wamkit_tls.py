"""Throwaway TLS material for WAMKit's HTTPS tests, made with the openssl CLI.

A private test CA (trusted only through WAMKit's identity-gated test seam
WAM_TEST_TRUSTED_CERTIFICATE, never by the system) signs: a valid
127.0.0.1 server certificate, an expired one and one for another host; a
second, self-signed certificate is trusted by nobody."""
import pathlib
import shutil
import subprocess

EXTENSIONS = 'basicConstraints=CA:FALSE\nkeyUsage=digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\nsubjectAltName={san}\n'


def openssl():
    for candidate in ('/opt/homebrew/opt/openssl@3/bin/openssl', shutil.which('openssl'), '/usr/bin/openssl'):
        if candidate and pathlib.Path(candidate).exists():
            return candidate
    raise RuntimeError('openssl not found')


def run(*args, cwd):
    subprocess.run([openssl(), *args], cwd=cwd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


def make(directory):
    d = pathlib.Path(directory)
    d.mkdir(parents=True, exist_ok=True)
    run('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-days', '2', '-subj', '/CN=WAMKit Test CA',
        '-keyout', 'ca.key', '-out', 'ca.pem', '-addext', 'basicConstraints=critical,CA:TRUE',
        '-addext', 'keyUsage=critical,keyCertSign,cRLSign', cwd=d)
    (d / 'index.txt').write_text('')
    (d / 'serial').write_text('1000\n')
    (d / 'ca.cnf').write_text(
        '[ca]\ndefault_ca=test\n[test]\ndir=.\ndatabase=index.txt\nserial=serial\nnew_certs_dir=.\n'
        'certificate=ca.pem\nprivate_key=ca.key\ndefault_md=sha256\npolicy=any\nunique_subject=no\n'
        'copy_extensions=none\n[any]\ncommonName=supplied\n')

    def leaf(name, san, start, end):
        run('req', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-subj', f'/CN={name}', '-keyout', f'{name}.key',
            '-out', f'{name}.csr', cwd=d)
        (d / f'{name}.ext').write_text(EXTENSIONS.format(san=san))
        run('ca', '-batch', '-config', 'ca.cnf', '-in', f'{name}.csr', '-out', f'{name}.pem', '-startdate', start,
            '-enddate', end, '-extfile', f'{name}.ext', '-notext', cwd=d)
        return d / f'{name}.pem', d / f'{name}.key'

    now = subprocess.check_output(['date', '-u', '-v-1d', '+%Y%m%d%H%M%SZ'], text=True).strip()
    soon = subprocess.check_output(['date', '-u', '-v+1d', '+%Y%m%d%H%M%SZ'], text=True).strip()
    result = dict(
        ca=d / 'ca.pem',
        valid=leaf('valid', 'IP:127.0.0.1', now, soon),
        expired=leaf('expired', 'IP:127.0.0.1', '20200101000000Z', '20200102000000Z'),
        wronghost=leaf('wronghost', 'DNS:wrong-host.invalid', now, soon))
    run('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-days', '2', '-subj', '/CN=127.0.0.1',
        '-addext', 'subjectAltName=IP:127.0.0.1', '-addext', 'extendedKeyUsage=serverAuth',
        '-keyout', 'untrusted.key', '-out', 'untrusted.pem', cwd=d)
    result['untrusted'] = (d / 'untrusted.pem', d / 'untrusted.key')
    return result
