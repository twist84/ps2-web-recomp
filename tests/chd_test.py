#!/usr/bin/env python3
"""Checks that ps2ctl turns CHD disc images into ISOs.

    python3 tests/chd_test.py path/to/ps2ctl

The first image makes ps2ctl download and build libchdr, so this needs the internet.
The images were made with chdman and hold 40 numbered sectors.
"""
import base64
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

IMAGE = b''.join(struct.pack('<I', i) * 512 for i in range(40))
FILES = {
    'dvd': (
        'eNrzdc7PLSjycGFgYKgBYtacqtzEqpzMpIzStLS0nMRkBhBgdGCAAKY6KAOoVgBIcTBM0I7NeLkszm19ek/lQhlOcx0TnRa2f8EPnhaeV3Q7vjHtUcKLOdm+'
        'au4MWIBLmIsCI9B0uMDbw4ycIFsW/Krfpag5g4Ehf9Wqe7JvDzcCRXmYFmT8/7/HOWiD56pVfrahpe+Y3x425AVKMC+Qm1t/WjjII2PSqlXB/qFzf8Ml4ubW'
        'H8cqMW9u/WGsEvfm1u9HlWAESTApMP/4VyrvcgNTQvjHv1ysEso//qVilTD+8S8Wq4Tzj3+hWCWCf/zzxSqR/OOfK1aJ4h//bLFKNP/4Z4pVYvKPf7pYJRb/'
        '+KeKVWLzj3+yWCUO//gnilXi8o9/vMgSwMi2Bsd8rxE3K5ASVGRWZJE7nSe5O+FMdF/UjeJryydssZm7Mj2XWzXp52n28ze2uR3cbJY5fZPP0lnP1kw3L78Z'
        've507L+k1wcAFQwQiw=='),
    'dvd_zstd': (
        'eNrzdc7PLSjycGFgYKgBYtaq4pIUBnTA6ABlMNVBGUC1AkCKg2GCdmzGy2VxbuvTeyoXynCa65jotLD9C37wtPC8otvxjWmPEl7MyfZVc2fAAlzCXBQYgabD'
        'BTS26v9NYOBPBRnOyMTwZ/f+D/+btaGitUB5JqAiZqBEc/yT9/tdkCRYQG7HJsEGlGDHJsEBlODEJsEFlODGJsEDlODFJsEHlODHJgEKIkFsEkJACWFsEiJA'
        'CVFsEmJACXFsEhJACUlsElJACWlsEjJACVlsEnJACXlsEgpACUVsEkpACWVsEipACVVsEmpACXW4BJBjDY753u8mrKDAUmRWZEmddse47OCM7TJbNzxf66+Y'
        'UWkddO6WmNfRz9P452/M6W1Oy7msnzLT2/RspF7e+03bY6ft/nP0egMAvpzYyw=='),
    'dvd_zlib': (
        'eNrzdc7PLSjycGFgYKgBYtaqnMwkBnTA6ABlMNVBGUC1AkCKg2GCdmzGy2VxbuvTeyoXynCa65jotLD9C37wtPC8otvxjWmPEl7MyfZVc2fAAlzCXBQYgabD'
        'Bd4eZuQE2bLgV/0uRc0ZDAz5q1bdk317uBEoysO0IOP//z3OQRs8V63ysw0tfcf89rAhL1CCeYHc3PrTwkEeGZNWrQr2D537Gy4RN7f+OFaJeXPrD2OVuDe3'
        'fj+qBCNIgkmB+ce/UnmXG5gSwj/+5WKVUP7xLxWrhPGPf7FYJZx//AvFKhH8458vVonkH/9csUoU//hni1Wi+cc/U6wSk3/808UqsfjHP1WsEpt//JPFKnH4'
        'xz9RrBKXf/zjRZYARrY1OOZ7v5uwAilBRWZFltRpd4zLDs7YLrN1w/O1/ooZldZB526JeR39PI1//sac3ua0nMv6KTO9Tc9G6uW937Q9dtruP0evNwAA/zkL'
        'nA=='),
    'dvd_as_cd': (
        'eNrzdc7PLSjycGFgYKgBYtbklJyq5JSqnOSUtBwGGGCsa4AwmLyhIkC1PkAxzglnGlUuCBeEBnjeDjF8MeP1yrqwHa57Bbm/BHPuse0LinrfxWJeF9lk6s+A'
        'BTh7hBgxMjCEwvghQY7O3laGCiGRAa5Wvv4uroYKwaFOYJ6fv5+rgluQo69rsJWJgUJAkKu7Y4AVkOGOpDjAHagcojTAPzgErAJorNXbwwc5DygwsBisXvtu'
        '/0ZpkXe1nCk8DAz/bFZlxRoFh671Tlu5qvTkHhBv/qqo6WfCQl9PsgTxxJMTJFgXJzxhAppi+/bwTt4DBgLMG7Rln9+ujz6/IErlgKmxd+har2dBQA03QRq2'
        'g7QvXnVN9fMqoIk1IKH9ICFGVIM8BcEGtU5YJl6/7OCD7Usl186MXJUVajQdZv3O0Ku7UuRCt+rNDAe671kwUOgnSIgPu0ETgQZNo4ZBk4AGtZFtEIMoOB4f'
        'Rvqzg1KNIJOgQKgE3zSfJTKT73Saxl6Kv38AAJtd5JI='),
    'cd_mode1': (
        'eNrzdc7PLSjycGFgYKgBYtbklKocBnTAWNcAYTA7Q0WAan2AYpwTPujv81my1bOqa/KjJQE/s5dkpH7paPi1PVvnzeLw/QtFH96uSuDJ3Re8jAELcPYIMWJk'
        'YIiE8UOCHJ29rQwVQiIDXK18/V1cDeODHMMVgkOdwCJ+/n6uCm5Bjr6uwVYmBgoBQa7ujgFWQIY7QgOQA1QOURrgHxwCVgE0OvPtjd2cRwJ4XB1f/rxef3R3'
        'UVJBUsAaS4NOrR0adf6C2kYqnpO+vNs63ej9QRaGM4vOxUXtfFRnzMgwecXm6dvuvIKI3SpeL8xg0G1V/fLEYj+GAzqv3iw1Pm/FyLAZqGjdHrCi9/+SEyRY'
        'Fyc8YQJamvv2miUfEyMPi+PsjOm/I/79DylocWEqepO1clLlwSOvg4/knVRVYmiI/LJ8/f4tz6LAZte/nPV7FlDsyk/v7TZXwPbG73q+UY0hQaz03yVlf1OQ'
        'dZ+nb7O5DpGrerYUJPf3HS+SxXlvr+3mBVrs4jib68c9Rzb3/6ZNyipCE5LPT1a7yWUWN1+pzPudMhPDDNf6X7+8s+WymBjSAp/rx36OgLph2nKoG77D7Xmy'
        'FOqGad6+IL//WZq+DuSYF+X5SDbnv722k9cJbLPWDk8LO8kv8TIWTkqMlt9sMietTXj8VTOp9FwpMLVtfuEfX/9y0myoPdfvXIP69ek6qD2TfsPdcAXmBlg4'
        'GPvjtdprx0lLuwv1iQ84Olme3Pi8xHNbU+/15R1XLa8LMgJNsq/9u9Q7D+bp4miYp3dDLfR+lw2Ru/s5ACo38ThU7rzNVZBj7u9lRLKaQRScfp/2tLKDaEEB'
        'QUHWXcu2VQaYfc39+Ha39f16CQCy3FTB'),
    'cd_mode2': (
        'eNrzdc7PLSjycGFgYKgBYtbklJwqBnTAWNcAYTBPgYoA1foAxTgnzNN78HzGejmBfI13+u/yNkdXnalQ6PzY829+GgdztNPMkMX1f//8lvywkQELcPYIMWJk'
        'YIiE8UOCHJ29rQwVQiIDXK18/V1cjeKDHMMVgkOdwCJ+/n6uCm5Bjr6uwVYmBgoBQa7ujgFWQIY7XIMhkANUDlEa4B8cAlYBNLqSgcH+q5C4U/77Bv38ppDM'
        'nRfddrZr2pS2r9rEl5qdsf/xxf/3D7+6f8To63V1wQmBeZ8kLoSrpp+pWJNz2fruGeu15Wu43Cp/RD2JLas+8oLpt4KgsIaJdE7uxtZ0/vJKYS4mv61ymwyW'
        'nd1jwbLpmrXQydDP5x4b1Eb8+sQik5wgwbo44QkT0BG1EEc4fkmsjzuW0LP/zIyuhIpteg6Kt/fONOKSY/hYFXGtS+7315u8XpN32oRExK3MFc7z+8V0Qk73'
        'yJlPbBL7fU/p3w/0klXcxnCYp+X1cQHPO73Pe514X1Vkc78LfnJtrdSxY2tmr5I1/3lwc6nGnyZmk08f2SR37m04KcBaEY3kkHqoQ37XKDZasx/f+op9+XrR'
        'h1Vvfkble7L/n8Nz8PzOC7bSerPmdYpfXHdQOXQdX2JCe8RUwf+fxTcxNSS9Dp6vkWF0Qyxl9taWg3n8FvFMkq526lbVkx4zLX99yHGZZ2Z1V3K1lctWu5T2'
        'KXPTlub/DG7J19NpUdRqn/81SSe3AdMpTkzpzg96ppyt9tIVZDu+YaJxyqJ2Qd47T7LmTnx3akb+r2tzS0/ouvgGLzi2uODdz80fvX1XbD22OrKjU1O1iPvl'
        '3bcbnBff/JavdmPtaTGNr9fMhBI6Y+YlKuv3ivQIybjava36Z6Bv/LOc9f603rxfFk0i6q4pORfvtL+dY4XFKZza98FOmWMrW5UbussuzTfs7gKmCVIMzd7a'
        '7vFGSSdesvQ/T1h3Otu3tPT/mWXd4lO99OR2pWxcYtc67560DHPzvz+PX/fb+MuwScYd29QqnD9xz6ETVpuX80dzpcXf71vSU7u+TUg7ZwZTUsTcmTqWSyqy'
        'hZX1H/keQHIKgxg4QzxtKeIA0YICgoKsCz03Par8r3Q3U+lO/aOPKQcAmrB39w=='),
    'cd_music': (
        'eNrzdc7PLSjycGFgYKgBYtbklKri5JS0HAZkwPQXymCGMYBqfRoYGDgn2PFeY5l+b3mk0L1MbvEbp/cItzhVKU/PvnT06K7STc+4LmtuMS89sfXAKgYswNkj'
        'xIiRgSESyn0aEuTo7G1lqBASGeBq5evv4moUH+QYrhAc6gQW8fP3c1VwC3L0dQ22MjFQCAhydXcMsAIy3OEaDIEcoHKI0gD/4BCwCphFoTCLIRYZQSxyDHXx'
        '9KeCJQwM6Rpb9f8mNHi8ZWIIOsLB90DyGMiyYyf2fr9XtHy6kWL/RoH2De+iLxnvyGe0/b62ik18xYRrGfeuMgbsLhfYdvT/f3vJKtEF9kbubvXL+nr++chK'
        '/p1pZfTLeLWyseaL/J2tzvW3zyld0jUFW8PA5MrAwMHAyPBHS4GFgSEbajcvM8Omw5yCD3TZQXZvOvEOBJRDuZS/Z0qXRQp/9eh+mKhw4L2BDQ/TD16JFQem'
        'FOxnD9gLtV7LRnTB/mceK/f/PLHGfo7gMvvFgmvsn3EstGc3N5o849+nCJlfm026WbHZnw+1XxdkP5fwg0weoPUL7tyT3rx9SvX72heTlq1/KfzXQv9M+6cG'
        'm7z9tZl//+Xur039K0dFNxRC3WALdIMzt/gBcSnm/2Awe3e5sGCpsOBH91RPRvnzbcUXfQz4TzcVTfDTv2k6wY//pik9XPHMxcXFQFhQ8KP8VFVWWrtCCOoK'
        'qGDNSb4WbMoYpEHJhNHr0CoOZgYGASZmZkZBZo33LTcLZP5P6Nsy4Zz9hxubUv4+uQIAVzF+9Q=='),
    'audio': (
        'eNrzdc7PLSjycGFgYKgBYtbklJyq5JSqnOSUtBwGGGCsa4AyuKAiQLU+QDHOCb3yTQ1Mp36uqXfYf2zW5WNm+u53G0Nmn+lfmXaneSbjPBsLq+hTThbi8xiw'
        'AGePECNGBoZQGD8kyNHZ28pQISQywNXKMdTF018hONQJzPPz93NVcAty9HUNtjIxUAgIcnV3DLACMtzB0r7+Lq6GQA5QOURpgH9wCFgFw/8flRIMnPplECtM'
        '20F8Rk59WQjfQjk5QYJ1ccITJhAP4ruHJ76zASkFRUYFReaK5XtmAACXG0Z1'),
    'child': (
        'eNrzdc7PLSjycGFgYKgBYtacqtzEqpzMpIzStLS0nMRkBhBgdGCAgjVQGqhWAEhxMLBrn3e5rb79Uu7DyGvnAx4V3i4wj3d4Jvhyq7WAdveu7xWhblsehU47'
        'wsv2L/jB08Lzim7HN6Y9SngxJ9tXzd0lzEWBEWg6zHCGtxcMGRkUeJg3XPr53Ua8YIIy2yUV1nlWfA2n2Rh+nGMCquABq+t1ncoKpJgElAUYBZi52d+qMgAA'
        'fNI6lA=='),
}
REFUSED = {'audio': 'not data', 'child': 'differences', 'garbage': 'Cannot read this CHD', 'cut': 'Cannot read this CHD'}


def main():
    ctl = Path(sys.argv[1]).resolve()
    files = {name: zlib.decompress(base64.b64decode(text)) for name, text in FILES.items()}
    files['garbage'] = b'x' * 5000
    files['cut'] = files['cd_mode2'][:-100]
    with tempfile.TemporaryDirectory(prefix='chd test ') as folder:
        for name, data in files.items():
            source, target = Path(folder, name + '.chd'), Path(folder, name + '.iso')
            source.write_bytes(data)
            done = subprocess.run([ctl, 'disc', 'iso', source, target], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if name in REFUSED:
                good = done.returncode != 0 and REFUSED[name] in done.stdout and not list(Path(folder).glob('*.iso*'))
            else:
                good = done.returncode == 0 and target.read_bytes() == IMAGE
                target.unlink(missing_ok=True)
            print('ok' if good else 'FAILED', name, flush=True)
            if not good:
                sys.exit(done.stdout)


main()
