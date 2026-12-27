"""Build NS Gen's GNM Body v4 skin and semantic identity controls (NumPy).
Usage: python3 scripts/pack_gnm.py /path/to/gnm_body.npz
Original Google GNM data, Apache-2.0. See LICENSE-GNM.txt and README.md.
"""
import hashlib
from pathlib import Path
import sys

import meshoptimizer
import numpy as np

ASSETS = Path(__file__).resolve().parents[1] / 'assets'
SHA = '262c7a3ff1a3b28926b3b251324a58c465eace7a8d1950c9da28f41db3556353'


def ramp(x):
    u = np.clip(x, 0, 1)
    return u * u * (3 - 2 * u)


def identity_controls(model, points, ids):
    """Project symmetric landmark displacements into the 100 face modes.
    Keep a local residual for changes such as lid aperture. Controls use
    millimetres relative to the midpoint of the two eye joints.
    """
    x, y, z = points.T
    a, side = np.abs(x), np.sign(x)

    def bell(cx, cy, rx, ry):
        return np.exp(-((a-cx)/rx)**2 - ((y-cy)/ry)**2)

    front = ramp((z+32)/42)
    nose = bell(0, -34, 20, 21) * ramp((z-14)/16)
    chin = bell(0, -111, 38, 23) * ramp((z+32)/40)
    mouth = bell(0, -71, 33, 16) * ramp((z+8)/32)
    eyes = bell(31, -1, 23, 17) * ramp((z+16)/18)
    corner = bell(24, -71, 13, 14) * front
    goals = np.zeros((18, len(x), 3))
    # Keep this order in sync with face_values() in src/gnm.ns.
    goals[0,:,0] = 8 * side * bell(51, -81, 29, 35) * ramp((z+103)/42)
    goals[1,:,2] = 8 * nose
    goals[2,:,0] = 4.5 * side * ramp(a/16) * ramp((z+36)/30) * bell(31, 0, 43, 33)
    goals[3,:,0] = 8 * side * ramp((a-31)/36) * bell(66, -25, 48, 73)
    goals[4,:,1] = 0.092 * np.minimum(y, 0) * ramp((z+85)/74)
    goals[5,:,2] = 8 * bell(45, -48, 24, 28) * front
    goals[6,:,1] = -8 * chin
    goals[7,:,2] = 9 * chin
    goals[8,:,2] = 5 * bell(29, 17, 33, 11) * front
    goals[9,:,0] = 0.30 * (a-31) * side * eyes
    goals[10,:,1] = 2.6 * np.tanh((y+1.6)/3.8) * eyes
    goals[11,:,1] = 0.22 * (a-31) * eyes
    goals[12,:,0] = 0.39 * x * bell(0, -41, 23, 13) * ramp((z-10)/10)
    goals[13,:,1] = -5 * bell(0, -38, 20, 21) * ramp((z-8)/12)
    goals[14,:,0] = 0.36 * x * mouth
    goals[15,:,1] = 0.50 * (y+71) * mouth
    goals[15,:,2] = 3.5 * mouth
    goals[16,:,1] = 6 * corner
    goals[17,:,1] = 6 * mouth
    basis = model['vertex_identity_basis'][161:261,ids].astype(float) * 1000
    joints = model['joint_identity_basis'][161:261,6:8].astype(float) * 1000
    basis -= joints.mean(1)[:,None]
    mask = y > -128
    b = basis[:,mask].reshape(100, -1)
    target = goals[:,mask].reshape(len(goals), -1)
    weights = np.linalg.solve(b @ b.T + np.eye(len(b))*110, b @ target.T)
    projected = (weights.T @ basis.reshape(100, -1)).reshape(goals.shape)
    # Blend the local sculpt with the correlated scan-based deformation.
    field = 0.55 * projected + 0.45 * goals
    # Anchor scalp and neck. Translate the eye sockets together with the eyes.
    field *= (ramp((65-y)/46) * ramp((y+133)/24) * ramp((z+155)/65))[None,:,None]
    field[2,:,0] = goals[2,:,0]
    # The neutral endpoints share the same topology and crown height.
    return field


def animation_rig(model):
    """Project control joints and weights onto NS Gen's animation palette."""
    names = ['root','spine04','spine02','spine01','neck01','head']
    parents = [-1,0,1,2,3,4]
    source = list(range(6))
    hands, tips = [], []
    for side, arm, leg, suffix in [(0,32,60,'_L'),(1,8,56,'_R')]:
        names.extend(key+suffix for key in ('clavicle','upperarm01','lowerarm01','wrist',
                                            'upperleg01','lowerleg01','foot'))
        start = len(source)
        parents.extend([3,20+side,22+side,start+2,0,start+4,start+5])
        source.extend([arm,arm+1,arm+2,arm+3,leg,leg+1,leg+2])
        hands.append((arm+4,start+3,suffix))
    names.extend(['scapula_L','scapula_R','upperarm_twist_L','upperarm_twist_R'])
    parents.extend([6,13,7,14])
    source.extend([33,9,33,9])
    for hand, wrist, suffix in hands:
        for finger in range(5):
            base = hand+4*finger
            for link in range(3):
                names.append(f'finger{finger+1}-{link+1}{suffix}')
                parents.append(len(source)-1 if link else wrist)
                source.append(base+link)
            tips.append(base+3)
    # Apply identical skeletal identity modes to the mesh and its rig.
    mapping = source+[7,6]+tips
    nodes = np.stack([model['template_joint_positions'], *proportions(model,'joint')])[:,mapping]
    skin = model['skinning_weights'].T
    weights = skin[:,source].copy()
    weights[:,5] += skin[:,6:8].sum(1)
    for side, leg in enumerate((60,56)):
        arm = 7+side*7
        nodes[:,20+side] = .28*nodes[:,arm-1]+.72*nodes[:,arm]
        nodes[:,22+side] = .63*nodes[:,arm]+.37*nodes[:,arm+1]
        weights[:,20+side] = .45*weights[:,arm-1]
        weights[:,arm-1] *= .55
        line = nodes[0,arm+1]-nodes[0,arm]
        twist = ramp(((model['template_vertex_positions']-nodes[0,arm])@line)/(line@line)*2)
        weights[:,22+side] *= twist
        weights[:,arm] *= 1-twist
        weights[:,12+7*side] += skin[:,leg+3]
    for i, tip in enumerate(tips):
        weights[:,26+3*i] += skin[:,tip]
    assert np.allclose(weights.sum(1), 1, atol=1e-5)
    bones = np.argsort(-weights, axis=1)[:,:4]
    weights = np.take_along_axis(weights,bones,axis=1)
    weights /= weights.sum(1,keepdims=True)
    return names, parents, nodes, np.column_stack((bones,weights))


def proportions(model, kind):
    names = model['identity_names']
    basis = model[kind+'_identity_basis']
    def pair(name):
        return basis[np.isin(names,['skel_left_'+name,'skel_right_'+name])].sum(0)
    return .17*pair('arm'), .10*(pair('knee')+pair('foot'))


def body_rows(model, pos, normal):
    """Use GNM body modes for mass and proportions. Project an upper-body
    muscle target onto the body basis and retain part of the local volume.
    Skeleton lengths and the adjustable waist/hip/chest are handled in NS.
    """
    basis = model['vertex_identity_basis'][61:161].astype(float)
    x,y,z = pos.T
    a = np.abs(x)
    torso = ramp((y-.98)/.34) * ramp((1.46-y)/.14)
    pec = np.exp(-((a-.083)/.084)**2 - ((y-1.25)/.10)**2)*ramp(z/.12)
    arm = ramp((a-.14)/.08) * ramp((.52-a)/.23) * ramp((y-.99)/.17)
    thigh = ramp((y-.43)/.22)*ramp((.88-y)/.2)
    target = normal * (.010*torso+.012*arm+.014*pec+.009*thigh)[:,None]
    b = basis.reshape(len(basis),-1)
    coeff = np.linalg.solve(b@b.T+np.eye(len(b))*.01,b@target.ravel())
    muscle = .65*(coeff@b).reshape(pos.shape)+.35*target
    # Keep the eye sockets and crown stable when changing body composition.
    fade = ramp((1.53-y)/.11)[:,None]
    mass = 1.24*basis[0]
    shape = 1.28*basis[1]-.2*basis[0]
    return np.column_stack((pos-.59*basis[0]*fade,muscle*fade,mass*fade,shape*fade,pos))


def skin_surface(model, group):
    faces = model['triangles']
    keep = (group['skin'][faces] > 0).all(1)
    faces = faces[keep]
    uv = model['triangle_uvs'][keep].reshape(-1,2)
    pos = model['template_vertex_positions'].astype(float)
    eyes = model['template_joint_positions'][6:8].mean(0)
    p = (pos-eyes)*1000
    # Sort by head membership so even decimated LODs have a dense head range.
    head = p[:,1] > -134
    rows, inv = np.unique(np.column_stack((head[faces.ravel()],faces.ravel(),uv)),
                          axis=0,return_inverse=True)
    ids = rows[:,1].astype(int)
    start = np.count_nonzero(rows[:,0]==0)
    a,b,c = pos[faces].transpose(1,0,2)
    normals = np.zeros_like(pos)
    for corner in faces.T:
        np.add.at(normals,corner,np.cross(b-a,c-a))
    normals /= np.maximum(np.linalg.norm(normals,axis=1,keepdims=True),1e-15)
    assert np.mean((pos[ids]*normals[ids]).sum(1)) > 0
    x,y,z = p.T
    lip = np.maximum(group['upper_lip'],group['lower_lip'])
    ao = 1-.8*group['mouth_sock']-.34*group['eye_sockets']
    ao -= .2*np.exp(-((np.abs(x)-31)/23)**2-(y/11)**2)*ramp(z/12)
    ao -= .3*np.exp(-((np.abs(x)-8)/6)**2-((y+44)/4)**2)*ramp((z-15)/10)
    ao -= .24*np.exp(-((y+71)/2)**2)*lip
    names, parents, nodes, skin = animation_rig(model)
    source = body_rows(model,pos,normals)[ids]
    rig = np.column_stack(nodes)
    for values in (source,rig):
        values *= 10
        values[:,:3] += [0,-7.83,.16]
    source[:,12:15] += [0,-7.83,.16]
    lengths = 10*np.column_stack(proportions(model,'vertex'))[ids]
    attrs = np.column_stack((source,rows[:,2:],skin[ids],ids,normals[ids],np.clip(ao[ids],.08,1),lengths))
    delta = identity_controls(model,p[ids[start:]],ids[start:])
    # Give the two presets different neutral contours while retaining
    # the same editable slider range and eye centres.
    attrs[start:,9:12] += .01*(-.44*delta[0]-.25*delta[1]-.23*delta[4]
                              +.31*delta[5]-.37*delta[8]+.20*delta[10])
    assert attrs.shape[1] == 36 and len(names) == 54
    blocks = [np.column_stack((parents,rig[:54])),rig[54:],[len(ids),start],attrs,lip[ids[start:]],delta]
    return names, blocks, pos[ids], inv.reshape(-1,3)


def levels(vertices,faces):
    # Collapse edges in a metric with extra resolution around the face.
    metric = vertices.copy()
    t = ramp((vertices[:,1]-1.42)/.13)
    metric += (vertices-[0,1.42,0])*t[:,None]*1.6
    # Retain profile depth (nose, lips and eyelids) at lower budgets.
    metric[:,2] *= 2
    metric = np.ascontiguousarray(metric,dtype=np.float32)
    src = np.ascontiguousarray(faces.ravel(),dtype=np.uint32)
    for budget in (9840,19840,39520,len(faces)):
        dest = np.empty_like(src)
        n = meshoptimizer.simplify(dest,src,metric,target_index_count=budget*3,target_error=1)
        ids,indices = np.unique(dest[:n],return_inverse=True)
        print(len(ids),n//3,'skin triangles')
        yield [len(ids),n],ids,indices


def main():
    path = Path(sys.argv[1])
    assert hashlib.sha256(path.read_bytes()).hexdigest() == SHA
    with np.load(path,allow_pickle=False) as model:
        group = dict(zip(model['vertex_group_names'],model['vertex_groups']))
        names, blocks, vertices, faces = skin_surface(model,group)
    for level in levels(vertices,faces):
        blocks.extend(level)
    with (ASSETS/'gnm.bin').open('wb') as out:
        out.write(b'NSG4')
        for name in names:
            out.write(name.encode('ascii').ljust(24,b'\0'))
        for block in blocks:
            np.asarray(block,dtype='<f4').tofile(out)


if __name__ == '__main__':
    main()
