"""Compile and exercise the integrated remote scroll-frame adapter."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parent.parent
header = (root / 'src/core/remote_scroll.h').read_text()
program = r'''
#include "remote_scroll.h"
#include <cassert>
#include <cmath>
#include <iostream>
using cutefish::core::RemoteScrollFrame;
void close(double a, double b) { assert(std::abs(a-b) < 1e-9); }
int main() {
    RemoteScrollFrame frame;
    // One wheel notch is 10 native axis units, independent of the raw delta.
    frame.axis(0, 120); frame.source(true); frame.value120(0, 120);
    auto event = frame.take();
    close(event.y, 10); close(event.x, 0); assert(event.discrete && !event.stop);
    // Source can follow axis. Precise touchpad deltas must remain precise.
    frame.axis(0, 0.75); frame.source(false);
    event = frame.take(); close(event.y, 0.75); assert(!event.discrete);
    // Both axes belong to one frame, rather than two scroll gestures.
    frame.axis(0, 4); frame.axis(1, -2); frame.source(false);
    event = frame.take(); close(event.x, -2); close(event.y, 4); assert(!event.discrete);
    // Pointer v5-v7 fallback uses whole notches; it must not add raw+steps.
    frame.axis(0, 7.5); frame.steps(0, 1); frame.source(true);
    event = frame.take(); close(event.y, 10); assert(event.discrete);
    // High-resolution wheel fractions survive and sum to one whole notch.
    double total = 0;
    for (int i=0; i<8; ++i) {
        frame.axis(0, 99); frame.steps(0, 0); frame.value120(0, 15);
        event=frame.take(); close(event.y, 1.25); assert(event.discrete); total += event.y;
    }
    close(total, 10);
    // Horizontal direction is preserved, including negative wheel steps.
    frame.value120(1, -120); event=frame.take(); close(event.x, -10); close(event.y, 0);
    // Two axis_stop events form one end event; the next frame is clean.
    frame.source(false); frame.stop(); frame.stop(); event=frame.take(); assert(event.stop);
    event=frame.take(); close(event.x, 0); close(event.y, 0); assert(!event.stop);
    // Ignore unknown axes and accumulate multiple deltas in the same frame.
    frame.axis(9, 100); frame.axis(0, 1); frame.axis(0, 2); frame.source(false);
    event=frame.take(); close(event.y, 3); close(event.x, 0); assert(!event.discrete);
    std::cout << "PASS: wheel, touchpad, frame ordering, diagonal scroll, stop and high-resolution fractions\n";
}
'''
with tempfile.TemporaryDirectory(prefix='cutefish-scroll-test-') as directory:
    folder = Path(directory)
    (folder / 'remote_scroll.h').write_text(header)
    (folder / 'test.cpp').write_text(program)
    binary = folder / 'scroll-test'
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', str(folder/'test.cpp'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
