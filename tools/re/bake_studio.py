"""Bake the neutral studio environment for nim. Requires numpy and opencv-python.
Source https://polyhaven.com/a/studio_small_09 (2k HDR, CC0).
Run from the repository root with the downloaded Radiance file as argument.
"""
import sys
import cv2
import numpy as np

source = cv2.imread(sys.argv[1], cv2.IMREAD_UNCHANGED)
assert source.shape == (1024, 2048, 3) and source.dtype == np.float32
# Keep HDR contrast but remove reflected colour casts from the studio walls.
lum = source @ np.array([0.0722, 0.7152, 0.2126], np.float32)
n = 256
v, u = np.mgrid[:n, :n].astype(np.float32) * (2/n) + (1/n-1)
one = np.ones_like(u)
xyz = np.array([(one,-v,-u),(-one,-v,u),(u,one,v),(u,-one,-v),(u,-v,one),(-u,-v,-one)])
xyz /= np.linalg.norm(xyz, axis=1, keepdims=True)
x,y,z = xyz.transpose(1,0,2,3)
# D3D cube directions in nim's Z-up world.
px = (0.5 + np.arctan2(y,x)/(2*np.pi))*2048 - 0.5
py = np.arccos(z)/np.pi*1024 - 0.5
cube = cv2.remap(lum, px.reshape(-1,n), py.reshape(-1,n), cv2.INTER_LINEAR,
                 borderMode=cv2.BORDER_WRAP).reshape(6,n,n)
weight = (1+u*u+v*v)**(-1.5)
mean = (weight*cube).sum()/(weight.sum()*6)
target_mean = 0.85
cube *= target_mean/mean
# Native ambient cube layout: mean, +X, -X, +Y, -Y, +Z, -Z.
diffuse = [target_mean]
for direction in (x,-x,y,-y,z,-z):
    w = np.maximum(direction,0)*weight
    diffuse.append((cube*w).sum()/w.sum())
data = np.concatenate((diffuse, cube.ravel())).astype('<f2')
assert np.isfinite(data).all()
data.tofile('assets/studio.f16')
print(data[:7], data.max())
