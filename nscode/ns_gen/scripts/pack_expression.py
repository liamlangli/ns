"""Bake NS Gen's expression controls and lossless, region-packed GNM v4 bases.
Run with the directory containing the three original v4_0 NPZ files.
Google GNM data and OpenXR conversion method, Apache 2.0, see LICENSE-GNM.txt.
"""
from pathlib import Path
import hashlib
import sys

import numpy as np

ASSETS = Path(__file__).resolve().parents[1] / 'assets'
FILES = {
    'body': '262c7a3ff1a3b28926b3b251324a58c465eace7a8d1950c9da28f41db3556353',
    'head': '89bfb586614cf9baf7afbbe552877d6e96ea9d1877117fb8d01ebca0b0a2fc44',
    'openxr_head': '92b12b276fa9612c529ff58ff68847691ba31ec3551f498f8f7e32a5dc544229',
}


def load_model(directory, variant):
    path = directory / f'gnm_{variant}.npz'
    if hashlib.sha256(path.read_bytes()).hexdigest() != FILES[variant]:
        raise ValueError(f'Expected the GNM v4.0 release of {path}')
    return np.load(path, allow_pickle=False)


def groups(model):
    return dict(zip(model['vertex_group_names'], model['vertex_groups']))


def masked_basis(model):
    g = groups(model)
    mask = (g['skin'] + g['lower_teeth_and_gums'] + g['tongue']) > 0
    mask &= g['upper_teeth_and_gums'] == 0
    b = model['expression_basis'][:, mask]
    return b.reshape(len(b), -1).astype(float)


def conversion(head, xr):
    # GNM OpenXRToPCAConverter solves on corresponding *head* vertices.
    # Only the coefficients, not the head vertex ordering, transfer to Body.
    pca, source = masked_basis(head), masked_basis(xr)
    return np.linalg.solve(pca @ pca.T + 1e-4*np.eye(383), pca @ source.T).T


def controls(xr, matrix):
    lanes = dict(zip(xr['expression_names'], matrix))
    def pair(name):
        return lanes[name+'_l'] + lanes[name+'_r']
    # Order matches expression_values(). Cache common combinations offline
    # so dragging a slider takes a single sparse vector add per active lane.
    result = np.array([
        lanes['eyes_closed_l'], lanes['eyes_closed_r'],
        lanes['jaw_drop'], pair('lip_corner_puller')*.85 + pair('cheek_raiser')*.32,
        pair('lip_corner_depressor')*.72, pair('lip_pucker')*.8,
        pair('cheek_puff')*.8, pair('inner_brow_raiser')*.74 + pair('outer_brow_raiser')*.68,
        pair('brow_lowerer')*.86, pair('lid_tightener')*.72,
        pair('upper_lip_raiser')*.6, lanes['tongue_out']*.85,
        lanes['tongue_up']*.75, 2*np.eye(383)[382]
    ])
    result[0,100:] = 0
    result[1,:100] = 0
    result[1,200:] = 0
    return result


def interiors(model, g):
    # Opaque inner-eye surface includes the full pupil basis. Omit the
    # clear outer cornea, whose highlight is handled by the skin shader.
    pos = model['template_vertex_positions']
    eyes = model['template_joint_positions'][6:8].mean(0)
    mask = (g['skin'] + g['eye_exteriors']) == 0
    ids = np.flatnonzero(mask)
    assert np.array_equal(ids, np.arange(31750,36333))
    f = model['triangles']
    faces = f[mask[f].all(1)] - ids[0]
    kind = np.select([g[k]>0 for k in ['pupils','irises','scleras','teeth','tongue']], [1,2,3,4,5], 6)
    return np.column_stack(((pos[ids]-eyes)*10,kind[ids])), faces


def save(name, tag, arrays):
    with (ASSETS / name).open('wb') as out:
        out.write(tag)
        for a in arrays:
            np.asarray(a, dtype='<f4').tofile(out)


def main(directory):
    with load_model(directory,'body') as body, load_model(directory,'head') as head, \
            load_model(directory,'openxr_head') as xr:
        assert np.array_equal(body['expression_names'], head['expression_names'])
        matrix = conversion(head, xr)
        basis = body['expression_basis']
        vertices, faces = interiors(body,groups(body))
        weights = controls(xr, matrix)
    raw = [matrix]
    for start, end in [(0,100),(100,200),(200,350),(350,382),(382,383)]:
        active = np.flatnonzero(basis[start:end].any(axis=(0,2)))
        raw.extend(([len(active)],active,basis[start:end,active]))
    save('gnm_basis.bin', b'GXB4', raw)
    fields = (weights @ basis.reshape(383,-1)).reshape(len(weights),-1,3)
    # Remove sub-micron tails only from the editor shortcuts.
    # Compensate for the PCA projection's residual lid opening.
    fields[:2,:,1] *= 1.29
    blocks = [[len(vertices),faces.size,len(weights)], vertices, faces]
    print(len(vertices), faces.shape)
    for field in fields:
        ids = np.flatnonzero(np.max(abs(field),axis=1)>1e-6)
        blocks.extend(([len(ids)],np.column_stack((ids,field[ids]*10))))
        print(len(ids),field[ids].min(0)*1000,field[ids].max(0)*1000)
    save('expression.bin',b'GXE4',blocks)


if __name__ == '__main__':
    main(Path(sys.argv[1]))
