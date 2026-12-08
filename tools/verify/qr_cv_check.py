import sys
import cv2

path = sys.argv[1] if len(sys.argv) > 1 else r'E:\Temp\qrtest2.png'
expect = 'https://www.bilibili.com/video/BV1GJ411x7h7'

img = cv2.imread(path, cv2.IMREAD_GRAYSCALE)
print('shape', img.shape, 'dtype', img.dtype)

det = cv2.QRCodeDetector()
data, pts, _ = det.detectAndDecode(img)
print('decoded:', repr(data))
print('corners:', None if pts is None else pts.reshape(-1, 2).tolist())

ok = data == expect
print('RESULT', 'PASS' if ok else 'FAIL')
sys.exit(0 if ok else 1)
