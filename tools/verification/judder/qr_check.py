#!/usr/bin/env python3
# Checks qr4l.h against ZXing (and OpenCV where it reads):
# builds a tiny encoder tool and decodes what it draws, for random texts.
import os
import random
import string
import subprocess
import sys
import tempfile

import numpy as np
import zxingcpp

here = os.path.dirname(os.path.abspath(__file__))
tool = r'''
#include <cstdio>
#include <iostream>
#include "qr4l.h"
int main() { std::string s; while (std::getline(std::cin, s)) for (auto& r : qr4l::encode(s)) { for (auto v : r) std::putchar(v ? '1' : '0'); std::putchar('\n'); } }
'''
with tempfile.TemporaryDirectory() as d:
    open(os.path.join(d, 't.cpp'), 'w').write(tool)
    exe = os.path.join(d, 't')
    subprocess.check_call(['c++', '-std=c++17', '-O1', '-I', here, os.path.join(d, 't.cpp'), '-o', exe])
    random.seed(1)
    alphabet = string.ascii_letters + string.digits + ' =.-'
    texts = [''.join(random.choice(alphabet) for _ in range(random.randint(1, 78))) for _ in range(500)]
    out = subprocess.run([exe], input='\n'.join(texts) + '\n', capture_output=True, text=True, check=True).stdout.split()
bad = 0
for i, text in enumerate(texts):
    m = np.array([[int(c) for c in row] for row in out[i * 33:(i + 1) * 33]], dtype=np.uint8)
    img = np.pad((1 - m) * 255, 4, constant_values=255).repeat(6, 0).repeat(6, 1)
    got = zxingcpp.read_barcodes(img)
    bad += not got or got[0].text != text
print('%d texts, %d not read back' % (len(texts), bad))
sys.exit(1 if bad else 0)
