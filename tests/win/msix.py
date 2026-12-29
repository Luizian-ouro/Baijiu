#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Make the packages that the test "msix" installs: msix.py DIRECTORY-WITH-PROGRAMS OUTPUT-DIRECTORY

They are written here from scratch, as the format is documented: ZIP archives with a manifest, a map with the hashes of
all blocks of the files, and a signature (PKCS #7) by a certificate that is made here too."""
import base64, hashlib, os, struct, subprocess, sys, zlib
from xml.sax.saxutils import quoteattr

BLOCK = 0x10000
PUBLISHER = 'CN=LSW Test, O="LSW, the project", C=XX'
UNSIGNED = 'CN=LSW Test, OID.2.25.311729368913984317654407730594956997722=1'
NAMESPACES = {
    '': 'http://schemas.microsoft.com/appx/manifest/foundation/windows10',
    'uap': 'http://schemas.microsoft.com/appx/manifest/uap/windows10',
    'uap3': 'http://schemas.microsoft.com/appx/manifest/uap/windows10/3',
    'uap5': 'http://schemas.microsoft.com/appx/manifest/uap/windows10/5',
    'uap10': 'http://schemas.microsoft.com/appx/manifest/uap/windows10/10',
    'desktop': 'http://schemas.microsoft.com/appx/manifest/desktop/windows10',
    'desktop6': 'http://schemas.microsoft.com/appx/manifest/desktop/windows10/6',
    'com': 'http://schemas.microsoft.com/appx/manifest/com/windows10',
    'rescap': 'http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities',
}


# --- signatures: PKCS #7 in DER ---

def der(tag, *parts):
    data = b''.join(parts)
    size = len(data)
    if size < 0x80:
        return bytes([tag, size]) + data
    count = (size.bit_length() + 7) // 8
    return bytes([tag, 0x80 | count]) + size.to_bytes(count, 'big') + data


def oid(text):
    first, second, *rest = map(int, text.split('.'))
    out = b''
    for n in [first * 40 + second] + rest:
        part = [n & 0x7f]
        while n > 0x7f:
            n >>= 7
            part.append(0x80 | n & 0x7f)
        out += bytes(reversed(part))
    return der(6, out)


SHA256 = der(0x30, oid('2.16.840.1.101.3.4.2.1'), der(5))
SPC_INDIRECT_DATA = oid('1.3.6.1.4.1.311.2.1.4')


def openssl(*args, data=None):
    return subprocess.run(['openssl', *args], input=data, check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE).stdout


class Certificate:
    """a certificate for signing code, and its root"""

    def __init__(self, directory, name, subject='/C=XX/O=LSW, the project/CN=LSW Test', days=3650, with_root=False):
        base = os.path.join(directory, name)
        self.key = base + '.key'
        self.root = base + '-root.cer'
        openssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', base + '-root.key', '-out', base + '-root.pem',
                '-days', '3650', '-subj', '/CN=LSW Test Root ' + name,
                '-addext', 'keyUsage=critical,keyCertSign,cRLSign')
        openssl('x509', '-in', base + '-root.pem', '-outform', 'DER', '-out', self.root)
        openssl('req', '-new', '-newkey', 'rsa:2048', '-nodes', '-keyout', self.key, '-out', base + '.csr', '-subj', subject,
                '-utf8')
        with open(base + '.ext', 'w') as f:
            f.write('basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n'
                    'extendedKeyUsage=codeSigning\n')
        openssl('x509', '-req', '-in', base + '.csr', '-CA', base + '-root.pem', '-CAkey', base + '-root.key',
                '-set_serial', '0x1234', '-days', str(days), '-extfile', base + '.ext', '-outform', 'DER', '-out', base + '.cer')
        with open(base + '.cer', 'rb') as f:
            self.der = f.read()
        self.others = b''
        if with_root:
            with open(self.root, 'rb') as f:
                self.others = f.read()
        self.issuer = openssl('x509', '-in', base + '-root.pem', '-noout', '-subject', '-nameopt', 'RFC2253')
        for ext in ('.csr', '.ext', '-root.key'):
            os.unlink(base + ext)
        self.issuer = self.name_of_issuer()

    def name_of_issuer(self):
        """the issuer in the certificate: TBSCertificate has a version, a number, an algorithm and then the name"""
        def element(data, pos):
            size, start = data[pos + 1], pos + 2
            if size & 0x80:
                count = size & 0x7f
                size, start = int.from_bytes(data[start:start + count], 'big'), start + count
            return start, start + size
        pos = element(self.der, element(self.der, 0)[0])[0]
        for _ in range(3):
            pos = element(self.der, pos)[1]
        return self.der[pos:element(self.der, pos)[1]]

    def sign(self, digests):
        """the contents of AppxSignature.p7x"""
        info = der(0x30, oid('1.3.6.1.4.1.311.2.1.30'), der(0x30, der(2, b'\1\1\0\0'), der(4, bytes(16)),
                                                          *[der(2, b'\0')] * 5))
        content = info + der(0x30, SHA256, der(4, digests))
        attributes = b''.join(sorted([
            der(0x30, oid('1.2.840.113549.1.9.3'), der(0x31, SPC_INDIRECT_DATA)),
            der(0x30, oid('1.2.840.113549.1.9.4'), der(0x31, der(4, hashlib.sha256(content).digest())))]))
        signed = openssl('dgst', '-sha256', '-sign', self.key, data=der(0x31, attributes))
        signer = der(0x30, der(2, b'\1'), der(0x30, self.issuer, der(2, b'\x12\x34')), SHA256, der(0xa0, attributes),
                     der(0x30, oid('1.2.840.113549.1.1.1'), der(5)), der(4, signed))
        return b'PKCX' + der(0x30, oid('1.2.840.113549.1.7.2'), der(0xa0, der(
            0x30, der(2, b'\1'), der(0x31, SHA256), der(0x30, SPC_INDIRECT_DATA, der(0xa0, der(0x30, content))),
            der(0xa0, self.der, self.others), der(0x31, signer))))


# --- archives ---

def percent(name):
    """a name as it is in the archive"""
    return ''.join(c if c.isalnum() and c.isascii() or c in "-._~/[]!$&'()*+,;=:@" else
                   ''.join('%%%02X' % b for b in c.encode()) for c in name).encode()


class Archive:
    def __init__(self):
        self.data = bytearray()
        self.records = []

    def add(self, name, data, compress=True, raw_name=None):
        """returns the size of the header and the sizes of the compressed blocks"""
        name = raw_name or percent(name)
        crc = zlib.crc32(data)
        if compress:
            z, body, sizes = zlib.compressobj(9, zlib.DEFLATED, -15), b'', []
            for pos in range(0, len(data), BLOCK):
                block = z.compress(data[pos:pos + BLOCK]) + z.flush(zlib.Z_FULL_FLUSH)
                sizes.append(len(block))
                body += block
            body += z.flush()
        else:
            body, sizes = data, []
        method = 8 if compress else 0
        header = struct.pack('<4s5H3I2H', b'PK\3\4', 45, 0, method, 0, 0x5821, crc, len(body), len(data), len(name), 0) + name
        self.records.append(struct.pack('<4s6H3I5H2I', b'PK\1\2', 45, 45, 0, method, 0, 0x5821, crc, len(body), len(data),
                                        len(name), 0, 0, 0, 0, 0, len(self.data)) + name)
        self.data += header + body
        return len(header), sizes

    def directory(self):
        """in the form for large archives, as other tools write it"""
        records, offset, count = b''.join(self.records), len(self.data), len(self.records)
        return (records + struct.pack('<4sQHHIIQQQQ', b'PK\6\6', 44, 45, 45, 0, 0, count, count, len(records), offset)
                + struct.pack('<4sIQI', b'PK\6\7', 0, offset + len(records), 1)
                + struct.pack('<4s4H2IH', b'PK\5\6', 0, 0, 0xffff, 0xffff, 0xffffffff, 0xffffffff, 0))


CONTENT_TYPES = {'xml': 'application/vnd.ms-appx.manifest+xml', 'exe': 'application/x-msdownload',
                 'dll': 'application/x-msdownload', 'png': 'image/png', 'txt': 'text/plain', 'msix': 'application/vnd.ms-appx',
                 'dat': 'application/octet-stream'}


def write_package(path, files, cert, bundle=False, tamper=None, raw_names={}):
    """files: name with slashes -> contents, in the order in which they get into the archive"""
    archive, block_map = Archive(), []
    offsets = {}
    for name, data in files.items():
        stored = name.endswith('.png') or name.endswith('.msix')
        offset = len(archive.data)
        header, sizes = archive.add(name, data, not stored, raw_names.get(name))
        offsets[name] = offset + header
        if bundle and name.endswith('.msix'):
            continue
        blocks = ''
        for i, pos in enumerate(range(0, len(data), BLOCK)):
            digest = base64.b64encode(hashlib.sha256(data[pos:pos + BLOCK]).digest()).decode()
            blocks += '<Block Hash="%s"%s/>' % (digest, ' Size="%d"' % sizes[i] if not stored else '')
        block_map.append('<File Name=%s Size="%d" LfhSize="%d">%s</File>'
                         % (quoteattr(name.replace('/', '\\')), len(data), header, blocks))
    if tamper == 'contents':
        pos = offsets['readme.txt'] + 5
        archive.data[pos] ^= 1
    block_map = ('<?xml version="1.0" encoding="UTF-8" standalone="no"?>\r\n'
                 '<BlockMap xmlns="http://schemas.microsoft.com/appx/2010/blockmap" '
                 'HashMethod="http://www.w3.org/2001/04/xmlenc#sha256">' + ''.join(block_map) + '</BlockMap>').encode()
    archive.add('AppxBlockMap.xml', block_map)
    types = {name.rsplit('.', 1)[1] for name in files if '.' in name.rsplit('/', 1)[-1]} | {'xml'}
    content_types = dict(CONTENT_TYPES, xml='application/vnd.ms-appx.bundlemanifest+xml') if bundle else CONTENT_TYPES
    content_types = ('<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\r\n'
                     '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                     + ''.join('<Default Extension="%s" ContentType="%s"/>' % (t, content_types.get(t, 'application/octet-stream'))
                               for t in sorted(types))
                     + '<Override PartName="/AppxBlockMap.xml" ContentType="application/vnd.ms-appx.blockmap+xml"/>'
                     '<Override PartName="/AppxSignature.p7x" ContentType="application/vnd.ms-appx.signature"/>'
                     '</Types>').encode()
    archive.add('[Content_Types].xml', content_types)
    if cert:
        sha = lambda data: hashlib.sha256(data).digest()
        digests = (b'APPX' + b'AXPC' + sha(archive.data) + b'AXCD' + sha(archive.directory())
                   + b'AXCT' + sha(content_types) + b'AXBM' + sha(block_map))
        if tamper == 'blockmap':
            digests = digests[:-1] + bytes([digests[-1] ^ 1])
        signature = bytearray(cert.sign(digests))
        if tamper == 'signature':
            signature[-1] ^= 1
        if tamper == 'directory':
            # another time in the directory only
            archive.records[0] = archive.records[0][:12] + b'\1' + archive.records[0][13:]
        archive.add('AppxSignature.p7x', bytes(signature))
    with open(path, 'wb') as f:
        f.write(archive.data + archive.directory())
    return offsets


# --- manifests ---

def manifest(name, arch='x64', version='1.0.0.0', publisher=PUBLISHER, resource=None, properties='', dependencies='',
             resources='<Resource Language="en-us"/>', applications='', extensions='', capabilities=None):
    if capabilities is None:
        capabilities = '<rescap:Capability Name="runFullTrust"/>' if applications else ''
    declared = ''.join(' xmlns%s="%s"' % (':' + prefix if prefix else '', uri) for prefix, uri in NAMESPACES.items())
    ignorable = ' '.join(prefix for prefix in NAMESPACES if prefix)
    return ('<?xml version="1.0" encoding="utf-8"?>\r\n'
            '<Package%s IgnorableNamespaces="%s">\r\n' % (declared, ignorable)
            + '  <Identity Name="%s" Publisher=%s Version="%s"%s%s/>\r\n'
              % (name, quoteattr(publisher), version, ' ProcessorArchitecture="%s"' % arch if arch else '',
                 ' ResourceId="%s"' % resource if resource else '')
            + '  <Properties>\r\n    <DisplayName>%s</DisplayName>\r\n    <PublisherDisplayName>LSW &amp; friends</PublisherDisplayName>\r\n'
              '    <Description>A package for tests</Description>\r\n    <Logo>Assets\\logo.png</Logo>%s\r\n  </Properties>\r\n'
              % (name.replace('.', ' '), properties)
            + '  <Resources>%s</Resources>\r\n' % resources
            + '  <Dependencies>\r\n    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.17763.0" '
              'MaxVersionTested="10.0.22621.0"/>%s\r\n  </Dependencies>\r\n' % dependencies
            + ('  <Capabilities>%s</Capabilities>\r\n' % capabilities if capabilities else '')
            + ('  <Applications>%s</Applications>\r\n' % applications if applications else '')
            + ('  <Extensions>%s</Extensions>\r\n' % extensions if extensions else '')
            + '</Package>\r\n').encode()


def application(name='App', exe='msixapp.exe', extensions='', attributes='EntryPoint="Windows.FullTrustApplication"', visual=''):
    return ('<Application Id="%s" Executable="%s" %s>'
            '<uap:VisualElements DisplayName="LSW test %s" Description="Program of a package" BackgroundColor="transparent" '
            'Square150x150Logo="Assets\\logo.png" Square44x44Logo="Assets\\small.png"%s>'
            '<uap:DefaultTile Wide310x150Logo="Assets\\logo.png" ShortName="LSW"/></uap:VisualElements>%s</Application>'
            % (name, exe, attributes, name, visual, '<Extensions>%s</Extensions>' % extensions if extensions else ''))


def bundle_manifest(name, version, packages, publisher=PUBLISHER):
    """packages: (type, version, architecture, resource id, file, offset, size, resources)"""
    items = ''
    for kind, ver, arch, resource, file, offset, size, resources in packages:
        items += ('<Package Type="%s" Version="%s"%s%s FileName="%s" Offset="%d" Size="%d"><Resources>%s</Resources>'
                  '<b4:Dependencies><b4:TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.17763.0" '
                  'MaxVersionTested="10.0.22621.0"/></b4:Dependencies></Package>'
                  % (kind, ver, ' Architecture="%s"' % arch if arch else '', ' ResourceId="%s"' % resource if resource else '',
                     file, offset, size, resources))
    return ('<?xml version="1.0" encoding="UTF-8"?>\r\n<Bundle SchemaVersion="5.0" IgnorableNamespaces="b4 b5" '
            'xmlns="http://schemas.microsoft.com/appx/2013/bundle" xmlns:b4="http://schemas.microsoft.com/appx/2018/bundle" '
            'xmlns:b5="http://schemas.microsoft.com/appx/2019/bundle"><Identity Name="%s" Publisher=%s Version="%s"/>'
            '<Packages>%s</Packages></Bundle>' % (name, quoteattr(publisher), version, items)).encode()


def png(size, color):
    """a square of one color"""
    chunk = lambda kind, data: struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress((b'\0' + bytes(color) * size) * size)) + chunk(b'IEND', b''))


def main():
    programs, out = sys.argv[1:]
    os.makedirs(out, exist_ok=True)
    cert = Certificate(out, 'trusted')
    unknown = Certificate(out, 'unknown', with_root=True)
    expired = Certificate(out, 'expired', days=-1)

    def program(name, bits):
        with open(os.path.join(programs, '%s%d%s' % (name[:-4], bits, name[-4:])), 'rb') as f:
            return f.read()

    def write(name, files, cert=cert, **kwargs):
        return write_package(os.path.join(out, name), files, cert, **kwargs)

    images = {'Assets/logo.png': png(150, (0, 100, 200, 255)), 'Assets/small.png': png(44, (200, 100, 0, 255))}
    # more than one block, and one that does not get smaller
    large = b''.join(b'%06d\n' % i for i in range(20000))
    noise = b''.join(hashlib.sha256(b'%d' % i).digest() for i in range(5000))
    readme = b'This is the file of a package.\r\n'
    bits = {'x64': 64, 'x86': 32}

    for arch in bits:
        files = {'AppxManifest.xml': manifest('LSW.Test.App', arch, applications=application()),
                 'msixapp.exe': program('msixapp.exe', bits[arch]), 'readme.txt': readme, 'Data/large.txt': large,
                 'Data/noise.dat': noise, 'Data/empty.txt': b'', 'Data/with space é.txt': readme, **images}
        write('app-%s.msix' % arch, files)
        files['AppxManifest.xml'] = manifest('LSW.Test.App', arch, '1.2.0.0', applications=application())
        files['readme.txt'] = b'This is another version.\r\n'
        write('app-1.2-%s.msix' % arch, files)

    # what must not be installed
    files = {'AppxManifest.xml': manifest('LSW.Test.Bad', 'neutral'), 'readme.txt': readme, **images}
    write('unsigned.msix', files, cert=None)
    write('unknown.msix', files, cert=unknown)
    write('expired.msix', files, cert=expired)
    for tamper in ('contents', 'blockmap', 'signature', 'directory'):
        write('tampered-%s.msix' % tamper, files, tamper=tamper)
    write('traversal.msix', files, raw_names={'readme.txt': b'%2e%2e/readme.txt'})
    write('traversal2.msix', files, raw_names={'readme.txt': b'a/..%5c..%5creadme.txt'})
    write('absolute.msix', files, raw_names={'readme.txt': b'C%3a/readme.txt'})
    write('unmapped.msix', files, raw_names={'readme.txt': b'readme2.txt'})
    files['AppxManifest.xml'] = manifest('LSW.Test.Bad', 'neutral', publisher='CN=Somebody else')
    write('publisher.msix', files)
    files['AppxManifest.xml'] = manifest('LSW.Test.Bad', 'arm64')
    write('arm64.msix', files)
    files['AppxManifest.xml'] = b'<Package>'
    write('manifest.msix', files)

    unsigned_publisher = 'CN=LSW Test, OID.2.25.311729368913984317654407730594956997722=1'
    files['AppxManifest.xml'] = manifest('LSW.Test.Unsigned', 'neutral', publisher=unsigned_publisher)
    write('unsigned-allowed.msix', files, cert=None)
    files['AppxManifest.xml'] = manifest('LSW.Test.Bad', 'neutral').replace(b'10.0.17763.0', b'10.0.65000.0')
    write('future.msix', files)

    # packages that need others
    for arch in bits:
        for version in ('1.0.0.0', '1.1.0.0'):
            files = {'AppxManifest.xml': manifest('LSW.Test.Framework', arch, version, properties='<Framework>true</Framework>'),
                     'msixdll.dll': program('msixdll.dll', bits[arch]), 'version.txt': version.encode(), **images}
            write('framework-%s-%s.msix' % (version[:3], arch), files)
        needs = '<PackageDependency Name="%s" MinVersion="1.0.0.0" Publisher=%s/>'
        files = {'AppxManifest.xml': manifest('LSW.Test.Needs', arch, applications=application(),
                                              dependencies=needs % ('LSW.Test.Framework', quoteattr(PUBLISHER))),
                 'msixapp.exe': program('msixapp.exe', bits[arch]), **images}
        write('needs-%s.msix' % arch, files)
        files['AppxManifest.xml'] = manifest('LSW.Test.Missing', arch, applications=application(),
                                             dependencies=needs % ('LSW.Test.Nowhere', quoteattr(PUBLISHER)))
        write('missing-%s.msix' % arch, files)

        # a package with everything that programs can use of it
        target = 'Executable="msixapp.exe" EntryPoint="Windows.FullTrustApplication"'
        extensions = (
            '<uap3:Extension Category="windows.appExecutionAlias" %s><uap3:AppExecutionAlias>'
            '<desktop:ExecutionAlias Alias="lsw-msix-test.exe"/></uap3:AppExecutionAlias></uap3:Extension>'
            '<uap3:Extension Category="windows.protocol" %s><uap3:Protocol Name="lsw-msix-test" Parameters="save &quot;%%1&quot;">'
            '<uap:DisplayName>LSW test protocol</uap:DisplayName></uap3:Protocol></uap3:Extension>'
            '<uap3:Extension Category="windows.fileTypeAssociation" %s><uap3:FileTypeAssociation Name="lswfiles" '
            'Parameters="save file &quot;%%1&quot;"><uap:DisplayName>LSW test file</uap:DisplayName>'
            '<uap:SupportedFileTypes><uap:FileType>.lswmsix</uap:FileType></uap:SupportedFileTypes>'
            '</uap3:FileTypeAssociation></uap3:Extension>'
            '<desktop:Extension Category="windows.startupTask" %s><desktop:StartupTask TaskId="LswTask" Enabled="true" '
            'DisplayName="LSW test task"/></desktop:Extension>'
            '<com:Extension Category="windows.comServer"><com:ComServer>'
            '<com:ExeServer Executable="msixapp.exe" Arguments="com" DisplayName="LSW test server">'
            '<com:Class Id="5a1c8f0e-7f1e-4b61-9d34-2f1a40a6c801" DisplayName="LSW test class"/></com:ExeServer>'
            '<com:SurrogateServer DisplayName="LSW test surrogate"><com:Class Id="5a1c8f0e-7f1e-4b61-9d34-2f1a40a6c802" '
            'Path="msixdll2.dll" ThreadingModel="Both"/></com:SurrogateServer></com:ComServer></com:Extension>'
            % (target, target, target, target))
        second = 'EntryPoint="Windows.FullTrustApplication" uap10:Parameters="save &quot;second program&quot;"'
        files = {'AppxManifest.xml': manifest('LSW.Test.Identity', arch,
                                              applications=application(extensions=extensions)
                                              + application('Second', 'bin\\second.exe', attributes=second)
                                              + application('Hidden', visual=' AppListEntry="none"')
                                              + application('Universal', attributes='EntryPoint="LSW.App"',
                                                            visual=' AppListEntry="none"'),
                                              dependencies=needs % ('LSW.Test.Framework', quoteattr(PUBLISHER))),
                 'msixapp.exe': program('msixapp.exe', bits[arch]), 'bin/second.exe': program('msixapp.exe', bits[arch]),
                 'msixdll2.dll': program('msixdll.dll', bits[arch]), 'readme.txt': readme, **images}
        write('identity-%s.msix' % arch, files)
        with open(os.path.join(out, 'identity-%s.appinstaller' % arch), 'w') as f:
            f.write('<?xml version="1.0" encoding="utf-8"?>\n<AppInstaller Uri="file:///identity.appinstaller" Version="1.0.0.0" '
                    'xmlns="http://schemas.microsoft.com/appx/appinstaller/2018"><MainPackage Name="LSW.Test.Identity" '
                    'Version="1.0.0.0" Publisher=%s ProcessorArchitecture="%s" Uri="identity-%s.msix"/></AppInstaller>\n'
                    % (quoteattr(PUBLISHER), arch, arch))
    optional = '<uap3:MainPackageDependency Name="LSW.Test.App"/>'
    write('optional.msix', {'AppxManifest.xml': manifest('LSW.Test.Optional', 'neutral', dependencies=optional),
                            'optional.txt': readme, **images})

    # the files of these are somewhere else: in another directory, or next to the manifest
    external = '<uap10:AllowExternalContent>true</uap10:AllowExternalContent>'
    trust = 'uap10:TrustLevel="mediumIL" uap10:RuntimeBehavior="win32App"'
    write('sparse.msix', {'AppxManifest.xml': manifest('LSW.Test.Sparse', 'neutral', properties=external,
                                                       applications=application(attributes=trust))})
    for arch in bits:
        # programs outside of a package say in their own manifest that they belong to it
        directory = os.path.join(out, 'external-' + arch)
        os.makedirs(directory, exist_ok=True)
        with open(os.path.join(directory, 'msixapp.exe'), 'wb') as f:
            f.write(program('msixapp.exe', bits[arch]))
        with open(os.path.join(directory, 'msixapp.exe.manifest'), 'w') as f:
            f.write('<?xml version="1.0" encoding="UTF-8"?>\n<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">'
                    '<assemblyIdentity type="win32" name="LSW.Test.msixapp" version="1.0.0.0"/>'
                    '<msix xmlns="urn:schemas-microsoft-com:msix.v1" publisher=%s packageName="LSW.Test.Sparse" '
                    'applicationId="App"/></assembly>\n' % quoteattr(PUBLISHER))
        os.makedirs(os.path.join(out, 'loose-' + arch, 'Assets'), exist_ok=True)
        files = {'AppxManifest.xml': manifest('LSW.Test.Loose', arch, applications=application()),
                 'msixapp.exe': program('msixapp.exe', bits[arch]), 'readme.txt': readme, **images}
        for name, data in files.items():
            with open(os.path.join(out, 'loose-' + arch, *name.split('/')), 'wb') as f:
                f.write(data)

    # an application for two architectures, and resources for another language
    contents = {}
    for arch in bits:
        files = {'AppxManifest.xml': manifest('LSW.Test.Bundle', arch, '3.1.0.0', applications=application()),
                 'msixapp.exe': program('msixapp.exe', bits[arch]), 'readme.txt': readme, **images}
        write('app_%s.msix' % arch, files)
        contents['app_%s.msix' % arch] = ('application', '3.1.0.0', arch, None, '<Resource Language="en-us"/>')
    for lang in ('de', 'fr'):
        write('app_lang-%s.msix' % lang, {
            'AppxManifest.xml': manifest('LSW.Test.Bundle', None, '3.1.0.0', resource='split.language-' + lang,
                                         properties='<ResourcePackage>true</ResourcePackage>',
                                         resources='<Resource Language="%s"/>' % lang),
            '%s/text.txt' % lang: b'Text\r\n', **images})
        contents['app_lang-%s.msix' % lang] = ('resource', '3.1.0.0', None, 'split.language-' + lang,
                                               '<Resource Language="%s"/>' % lang)
    files = {}
    for name in contents:
        with open(os.path.join(out, name), 'rb') as f:
            files[name] = f.read()
        os.unlink(os.path.join(out, name))
    offsets = write_package(os.path.join(out, 'app.msixbundle'), dict(files), None, bundle=True)
    items = [(kind, version, arch, resource, name, offsets[name], len(files[name]), resources)
             for name, (kind, version, arch, resource, resources) in contents.items()]
    files['AppxMetadata/AppxBundleManifest.xml'] = bundle_manifest('LSW.Test.Bundle', '2024.1.0.0', items)
    write('app.msixbundle', files, bundle=True)


if __name__ == '__main__':
    main()
