# Test media for working on the video editor by hand (the app's own --selftest makes
# what it needs itself, with Media Foundation, and needs none of this).
#
#   python tools/make_test_media.py [out-dir]      (default: testmedia/ beside tools/)
#
# Needs ffmpeg on PATH, numpy and Pillow. Every video frame carries its own index as
# a row of ten black/white blocks (bit 0 leftmost), so a decoder's frame accuracy can
# be read straight off the picture; a red square marks the stored frame's top-left
# corner and a green one its top-right, so a rotation can be read off it too.
import os, subprocess, sys
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(HERE), 'testmedia')
os.makedirs(OUT, exist_ok=True)

BITS, BLOCK, STEP, X0, Y0 = 10, 32, 40, 64, 64

def frame(n, w, h):
    img = np.full((h, w, 3), 128, np.uint8)
    for b in range(BITS):
        x = X0 + b * STEP
        img[Y0:Y0 + BLOCK, x:x + BLOCK] = 255 if (n >> b) & 1 else 0
    img[0:48, 0:48] = (255, 0, 0)
    img[0:48, w - 48:w] = (0, 255, 0)
    return img

def video(name, w, h, fps, count, extra=(), audio=True, codec=('-c:v', 'libx264', '-g', '48', '-bf', '2', '-crf', '12')):
    path = os.path.join(OUT, name)
    rate = fps if isinstance(fps, str) else str(fps)
    cmd = ['ffmpeg', '-y', '-loglevel', 'error', '-f', 'rawvideo', '-pix_fmt', 'rgb24',
           '-s', f'{w}x{h}', '-r', rate, '-i', '-']
    if audio:
        # A 440 Hz tone with a 1 kHz beep for the frame at 1.0 s: something to check
        # sync against.
        cmd += ['-f', 'lavfi', '-i',
                "aevalsrc='0.3*sin(2*PI*440*t)+if(between(t,1,1.1),0.5*sin(2*PI*1000*t),0)':s=48000:c=stereo",
                '-shortest', '-c:a', 'aac', '-b:a', '160k']
    cmd += list(codec) + ['-pix_fmt', 'yuv420p'] + list(extra) + [path]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    for n in range(count):
        p.stdin.write(frame(n, w, h).tobytes())
    p.stdin.close()
    if p.wait() != 0:
        print('failed:', name)
    else:
        print('wrote', path)
    return path

video('frames720.mp4', 1280, 720, 30, 120)
video('frames1080.mp4', 1920, 1080, 30, 60)
video('ntsc.mp4', 1280, 720, '30000/1001', 90)
video('hevc.mp4', 1280, 720, 30, 60, codec=('-c:v', 'libx265', '-x265-params', 'log-level=error', '-tag:v', 'hvc1'))
plain = video('rot_src.mp4', 640, 360, 30, 30, audio=False)
for deg in (90, 180, 270):
    out = os.path.join(OUT, f'rot{deg}.mp4')
    subprocess.run(['ffmpeg', '-y', '-loglevel', 'error', '-display_rotation', str(deg), '-i', plain,
                    '-c', 'copy', out], check=True)
    # What ffmpeg shows: it turns the picture upright by itself.
    subprocess.run(['ffmpeg', '-y', '-loglevel', 'error', '-i', out, '-frames:v', '1',
                    os.path.join(OUT, f'rot{deg}_ffmpeg.png')], check=True)
    print('wrote', out)

Image.fromarray(frame(7, 800, 600)).save(os.path.join(OUT, 'still.png'))
# A phone photo stored sideways: EXIF orientation 6 says "turn 90 degrees clockwise".
img = Image.fromarray(frame(9, 800, 600))
exif = img.getexif(); exif[0x0112] = 6
img.save(os.path.join(OUT, 'still_exif6.jpg'), exif=exif, quality=95)
subprocess.run(['ffmpeg', '-y', '-loglevel', 'error', '-f', 'lavfi', '-i',
                'sine=frequency=330:duration=3:sample_rate=44100', os.path.join(OUT, 'tone.wav')], check=True)
print('done:', OUT)
