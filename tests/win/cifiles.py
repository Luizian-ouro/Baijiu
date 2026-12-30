#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Make the signed programs for the test "ci": cifiles.py PROGRAM OUTPUT-DIRECTORY

Each is a copy of PROGRAM with a signature (Authenticode: PKCS #7 with the digest of the file) that is right or wrong in
its own way.  The certificates are made here too.  expected.txt says what the check has to find:

    name status algorithm subject time subject-of-the-stamp"""
import datetime, hashlib, os, struct, sys
from msix import der, oid, openssl, SPC_INDIRECT_DATA

DATA, SIGNED_DATA = oid('1.2.840.113549.1.7.1'), oid('1.2.840.113549.1.7.2')
CONTENT_TYPE, DIGEST, SIGNING_TIME, COUNTERSIGNATURE = (oid('1.2.840.113549.1.9.%d' % i) for i in (3, 4, 5, 6))
TOKEN, TOKEN_INFO = oid('1.3.6.1.4.1.311.3.3.1'), oid('1.2.840.113549.1.9.16.1.4')
NESTED = oid('1.3.6.1.4.1.311.2.4.1')
CODE_SIGNING, TIME_STAMPING, SERVER, LIFETIME = ('1.3.6.1.5.5.7.3.3', '1.3.6.1.5.5.7.3.8', '1.3.6.1.5.5.7.3.1',
                                                 '1.3.6.1.4.1.311.10.3.13')
HASHES = {'md5': ('1.2.840.113549.2.5', 0x8003), 'sha1': ('1.3.14.3.2.26', 0x8004),
          'sha256': ('2.16.840.1.101.3.4.2.1', 0x800c), 'sha384': ('2.16.840.1.101.3.4.2.2', 0x800d),
          'sha512': ('2.16.840.1.101.3.4.2.3', 0x800e)}
RSA = der(0x30, oid('1.2.840.113549.1.1.1'), der(5))
OK, INVALID_FORMAT, INVALID_HASH, REVOKED, EXPIRED, INVALID_SIGNATURE = (0, 0xc000007b, 0xc0000428, 0xc0000603, 0xc0000605,
                                                                         0xc000a000)


def number(value):
    return der(2, value.to_bytes(value.bit_length() // 8 + 1, 'big'))


def algorithm(name):
    return der(0x30, oid(HASHES[name][0]), der(5))


def digest(name, data):
    return hashlib.new(name, data).digest()


def utc(year, month=1):
    return der(0x17, b'%02d%02d01000000Z' % (year % 100, month))


def name(text):
    return der(0x30, der(0x31, der(0x30, oid('2.5.4.10'), der(0x0c, b'LSW'))),
               der(0x31, der(0x30, oid('2.5.4.3'), der(0x0c, text.encode()))))


class Certificate:
    serial = 0x5000

    def __init__(self, directory, subject, issuer=None, usages=(), years=(2010, 2049), curve=False, authority=False):
        self.name, self.curve, self.years = subject, curve, years
        self.key = os.path.join(directory, subject.replace(' ', '-') + '.key')
        self.issuer = issuer or self
        Certificate.serial += 1
        self.serial = Certificate.serial
        if curve:
            openssl('genpkey', '-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:P-256', '-out', self.key)
        else:
            openssl('genpkey', '-algorithm', 'RSA', '-pkeyopt', 'rsa_keygen_bits:2048', '-out', self.key)
        extensions = [der(0x30, oid('2.5.29.19'), der(1, b'\xff'), der(4, der(0x30, *[der(1, b'\xff')] * (authority or not issuer))))]
        if usages:
            extensions.append(der(0x30, oid('2.5.29.37'), der(4, der(0x30, *map(oid, usages)))))
        self.tbs = der(0x30, der(0xa0, number(2)), number(self.serial), self.issuer.signature_algorithm(),
                       name(self.issuer.name), der(0x30, utc(years[0]), utc(years[1])), name(subject),
                       openssl('pkey', '-in', self.key, '-pubout', '-outform', 'DER'), der(0xa3, der(0x30, *extensions)))
        self.der = der(0x30, self.tbs, self.issuer.signature_algorithm(), der(3, b'\0' + self.issuer.sign('sha256', self.tbs)))

    def signature_algorithm(self):
        if self.curve:
            return der(0x30, oid('1.2.840.10045.4.3.2'))
        return der(0x30, oid('1.2.840.113549.1.1.11'), der(5))

    def sign(self, hash, data):
        return openssl('dgst', '-' + hash, '-sign', self.key, data=data)

    def signer_info(self, hash, attributes, unsigned=b''):
        """the signature of some attributes; returns also what a countersignature is about"""
        attributes = b''.join(sorted(attributes))
        signature = self.sign(hash, der(0x31, attributes))
        info = der(0x30, number(1), der(0x30, name(self.issuer.name), number(self.serial)), algorithm(hash),
                   der(0xa0, attributes), der(0x30, oid('1.2.840.10045.2.1')) if self.curve else RSA, der(4, signature),
                   der(0xa1, unsigned(signature)) if callable(unsigned) else b'')
        return info


def attribute(type, *values):
    return der(0x30, type, der(0x31, *values))


def message(version, hash, content, certificates, signer):
    return der(0x30, SIGNED_DATA, der(0xa0, der(0x30, number(version), der(0x31, algorithm(hash)), content,
                                                der(0xa0, *[c.der for c in certificates]), der(0x31, signer))))


def countersignature(stamper, time, hash='sha1', claim=None):
    """the older time stamps; with claim, somebody has changed the time"""
    def make(signature):
        def attributes(t):
            return [attribute(CONTENT_TYPE, DATA), attribute(SIGNING_TIME, t),
                    attribute(DIGEST, der(4, digest(hash, signature)))]
        info = stamper.signer_info(hash, attributes(time))
        if claim:
            info = info.replace(time, claim)
        return attribute(COUNTERSIGNATURE, info)
    return make


def token(stamper, time, hash='sha256', other=b''):
    """a time stamp as in RFC 3161; with other, for some other signature"""
    def make(signature):
        info = der(0x30, number(1), oid('1.2.3.4'), der(0x30, algorithm(hash), der(4, digest(hash, other or signature))),
                   number(77), der(0x18, time))
        attributes = [attribute(CONTENT_TYPE, TOKEN_INFO), attribute(DIGEST, der(4, digest(hash, info)))]
        return attribute(TOKEN, message(3, hash, der(0x30, TOKEN_INFO, der(0xa0, der(4, info))), [stamper],
                                        stamper.signer_info(hash, attributes)))
    return make


class Program:
    def __init__(self, data):
        data = bytearray(data)
        data += bytes(-len(data) % 8)
        self.header = struct.unpack_from('<I', data, 0x3c)[0] + 24
        self.directory = self.header + (144 if data[self.header:self.header + 2] == b'\x0b\2' else 128)
        assert data[self.directory:self.directory + 8] == bytes(8)
        self.data = data

    def digest(self, hash):
        return digest(hash, self.data[:self.header + 64] + self.data[self.header + 68:self.directory] +
                      self.data[self.directory + 8:])

    def signature(self, signer, others=(), hash='sha256', unsigned=b'', file_digest=None, wrong_content=None):
        def content(d):
            return der(0x30, oid('1.3.6.1.4.1.311.2.1.15'), der(0x30, der(3, b'\0'), der(0xa0, der(0xa2, der(0x80))))) + der(
                0x30, algorithm(hash), der(4, d))
        inner = content(file_digest or self.digest(hash))
        info = signer.signer_info(hash, [attribute(CONTENT_TYPE, SPC_INDIRECT_DATA), attribute(DIGEST, der(4, digest(hash, inner)))],
                                  unsigned)
        return message(1, hash, der(0x30, SPC_INDIRECT_DATA, der(0xa0, der(0x30, content(wrong_content) if wrong_content else inner))),
                       [signer, *others], info)

    def signed(self, *signatures, behind=b''):
        table = b''
        for data in signatures:
            size = 8 + len(data)
            data += bytes(-size % 8)
            table += struct.pack('<IHH', 8 + len(data), 0x200, 2) + data
        out = bytearray(self.data)
        struct.pack_into('<II', out, self.directory, len(out), len(table))
        struct.pack_into('<I', out, self.header + 64, 0x12345678)   # not part of the digest
        return out + table + behind


def filetime(year, month):
    delta = datetime.datetime(year, month, 1) - datetime.datetime(1601, 1, 1)
    return delta.days * 86400 * 10**7


def main(source, directory):
    os.makedirs(directory, exist_ok=True)
    with open(source, 'rb') as f:
        program = Program(f.read())
    root = Certificate(directory, 'LSW Test Root')
    foreign = Certificate(directory, 'LSW Foreign Root')
    middle = Certificate(directory, 'LSW Test CA', root, authority=True)
    signer = Certificate(directory, 'LSW Test Signer', middle, [CODE_SIGNING])
    curve = Certificate(directory, 'LSW Test Curve', middle, [CODE_SIGNING], curve=True)
    old = Certificate(directory, 'LSW Test Old', middle, [CODE_SIGNING], years=(2015, 2018))
    lifetime = Certificate(directory, 'LSW Test Lifetime', middle, [CODE_SIGNING, LIFETIME], years=(2015, 2018))
    server = Certificate(directory, 'LSW Test Server', middle, [SERVER])
    anything = Certificate(directory, 'LSW Test Anything', middle)
    stranger = Certificate(directory, 'LSW Foreign Signer', foreign, [CODE_SIGNING])
    usurper = Certificate(directory, 'LSW Test Usurper', signer, [CODE_SIGNING])   # its issuer isn't an authority
    banned = Certificate(directory, 'LSW Test Banned', middle, [CODE_SIGNING])
    stamper = Certificate(directory, 'LSW Test Clock', root, [TIME_STAMPING], years=(2014, 2024))
    false_stamper = Certificate(directory, 'LSW Foreign Clock', foreign, [TIME_STAMPING], years=(2014, 2024))
    for cert in (root, foreign, banned):
        with open(os.path.join(directory, cert.name.split()[1].lower() + ('' if cert is not banned else '-banned') + '.cer'), 'wb') as f:
            f.write(cert.der)

    expected = []

    def add(name, data, status, hash='', subject='', time=0, clock=''):
        with open(os.path.join(directory, name), 'wb') as f:
            f.write(data)
        expected.append('%s;%x;%x;%s;%x;%s\r\n' % (name, status, HASHES[hash][1] if hash else 0, subject, time, clock))

    def sign(cert, *others, **args):
        return program.signature(cert, [middle, *others], **args)

    t2017, late, before = utc(2017, 3), utc(2019, 3), filetime(2017, 3)
    add('unsigned.exe', program.data, INVALID_HASH)
    add('text.exe', b'This is not a program. ' * 100, INVALID_FORMAT)
    add('tiny.exe', b'MZ', INVALID_FORMAT)
    add('good.exe', program.signed(sign(signer)), OK, 'sha256', signer.name)
    add('sha1.exe', program.signed(sign(signer, hash='sha1')), OK, 'sha1', signer.name)
    add('sha384.exe', program.signed(sign(signer, hash='sha384')), OK, 'sha384', signer.name)
    add('sha512.exe', program.signed(sign(signer, hash='sha512')), OK, 'sha512', signer.name)
    add('md5.exe', program.signed(sign(signer, hash='md5')), INVALID_HASH)
    add('curve.exe', program.signed(sign(curve)), OK, 'sha256', curve.name)
    add('two.exe', program.signed(sign(old, hash='sha1'), sign(signer)), OK, 'sha256', signer.name)
    add('nested.exe', program.signed(sign(signer, hash='sha1', unsigned=lambda s: attribute(NESTED, sign(curve)))), OK, 'sha256',
        curve.name)
    # the digest in the inner signature is wrong, but the outer one is good
    add('half.exe', program.signed(sign(signer, hash='sha1', unsigned=lambda s: attribute(NESTED, sign(
        curve, file_digest=bytes(32))))), OK, 'sha1', signer.name)

    changed = program.signed(sign(signer))
    changed[program.directory + 200] ^= 1
    add('changed.exe', changed, INVALID_HASH, 'sha256')
    add('behind.exe', program.signed(sign(signer), behind=b'something more..'), INVALID_HASH)
    # somebody writes the digest of another program into a signature that is right
    add('swapped.exe', program.signed(sign(signer, file_digest=bytes(32), wrong_content=program.digest('sha256'))),
        INVALID_SIGNATURE, 'sha256')
    broken = sign(signer)
    broken = broken[:-20] + bytes(20)
    add('broken.exe', program.signed(broken), INVALID_SIGNATURE, 'sha256')
    add('short.exe', program.signed(sign(signer)[:-300]), INVALID_HASH)
    add('foreign.exe', program.signed(program.signature(stranger, [foreign])), INVALID_HASH, 'sha256', stranger.name)
    add('alone.exe', program.signed(program.signature(signer)), INVALID_HASH, 'sha256', signer.name)
    add('usurper.exe', program.signed(sign(usurper, signer)), INVALID_HASH, 'sha256', usurper.name)
    add('server.exe', program.signed(sign(server)), INVALID_HASH, 'sha256', server.name)
    add('anything.exe', program.signed(sign(anything)), INVALID_HASH, 'sha256', anything.name)
    add('banned.exe', program.signed(sign(banned)), REVOKED, 'sha256', banned.name)

    add('expired.exe', program.signed(sign(old)), EXPIRED, 'sha256', old.name)
    add('stamped.exe', program.signed(sign(old, stamper, unsigned=countersignature(stamper, t2017))), OK, 'sha256', old.name,
        before, stamper.name)
    add('stamped256.exe', program.signed(sign(old, stamper, unsigned=countersignature(stamper, t2017, 'sha256'))), OK, 'sha256',
        old.name, before, stamper.name)
    add('token.exe', program.signed(sign(old, unsigned=token(stamper, b'20170301000000Z'))), OK, 'sha256', old.name,
        before, stamper.name)
    add('fraction.exe', program.signed(sign(old, unsigned=token(stamper, b'20170301000000.25Z', 'sha512'))), OK, 'sha256', old.name,
        before + 2500000, stamper.name)
    add('late.exe', program.signed(sign(old, stamper, unsigned=countersignature(stamper, late))), EXPIRED, 'sha256', old.name,
        filetime(2019, 3), stamper.name)
    add('lifetime.exe', program.signed(sign(lifetime, stamper, unsigned=countersignature(stamper, t2017))), EXPIRED, 'sha256',
        lifetime.name, before, stamper.name)
    # stamps that prove nothing
    add('claim.exe', program.signed(sign(old, stamper, unsigned=countersignature(stamper, late, claim=t2017))), EXPIRED, 'sha256',
        old.name)
    add('other.exe', program.signed(sign(old, unsigned=token(stamper, b'20170301000000Z', other=b'other'))), EXPIRED, 'sha256',
        old.name)
    add('clock.exe', program.signed(sign(old, unsigned=token(false_stamper, b'20170301000000Z'))), EXPIRED, 'sha256', old.name)
    add('noclock.exe', program.signed(sign(old, unsigned=token(signer, b'20170301000000Z'))), EXPIRED, 'sha256', old.name)
    add('future.exe', program.signed(sign(signer, unsigned=token(stamper, b'20480301000000Z'))), OK, 'sha256', signer.name)

    with open(os.path.join(directory, 'expected.txt'), 'w', newline='') as f:
        f.write(''.join(expected))
    for file in os.listdir(directory):
        if file.endswith('.key'):
            os.unlink(os.path.join(directory, file))


if __name__ == '__main__':
    main(*sys.argv[1:])
