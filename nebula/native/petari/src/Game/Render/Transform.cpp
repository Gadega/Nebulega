#include "Game/Render/Model.hpp"
#include "Game/Render/Transform.hpp"
#include <nebula_geometry.hpp>
#include "Game/Util/Tunable.hpp"
#if defined(NEBULA_PS3)
#include <string.h>
#include <nebula_ps3_animation_host.h>
#endif

NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMaya_f1, "textureMtxMaya.f1", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMaya_f2, "textureMtxMaya.f2", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMaya_f3, "textureMtxMaya.f3", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMaya_f4, "textureMtxMaya.f4", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMayaOld_f1, "textureMtxMayaOld.f1", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMayaOld_f2, "textureMtxMayaOld.f2", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMayaOld_f3, "textureMtxMayaOld.f3", 0.5f);
NEBULA_TUNABLE_NAMED(f32, cNum_textureMtxMayaOld_f4, "textureMtxMayaOld.f4", 0.5f);

// Snapshot every mutable tuning input used by the Maya texture transforms.
void textureMtxTunables(f32 *out) {
    const f32 values[8]={cNum_textureMtxMaya_f1,cNum_textureMtxMaya_f2,cNum_textureMtxMaya_f3,cNum_textureMtxMaya_f4,
        cNum_textureMtxMayaOld_f1,cNum_textureMtxMayaOld_f2,cNum_textureMtxMayaOld_f3,cNum_textureMtxMayaOld_f4};
    __builtin_memcpy(out,values,sizeof(values));
}

void billboardMtx(Mtx mtx) {
    f32 x = (mtx[0][0] * mtx[0][0]) + (mtx[1][0] * mtx[1][0]) + (mtx[2][0] * mtx[2][0]);
    f32 y = (mtx[0][1] * mtx[0][1]) + (mtx[1][1] * mtx[1][1]) + (mtx[2][1] * mtx[2][1]);
    f32 z = (mtx[0][2] * mtx[0][2]) + (mtx[1][2] * mtx[1][2]) + (mtx[2][2] * mtx[2][2]);

    if (x > 0.0f) {
        x = sqrt(x);
    }

    if (y > 0.0f) {
        y = sqrt(y);
    }

    if (z > 0.0f) {
        z = sqrt(z);
    }

    mtx[0][0] = x;
    mtx[0][1] = 0.0f;
    mtx[0][2] = 0.0f;
    mtx[2][0] = 0.0f;
    mtx[2][1] = 0.0f;
    mtx[1][0] = 0.0f;
    mtx[1][1] = y;
    mtx[1][2] = 0.0f;
    mtx[2][2] = z;
}

void billboardYMtx(Mtx mtx) {
    f32 x = (mtx[0][0] * mtx[0][0]) + (mtx[1][0] * mtx[1][0]) + (mtx[2][0] * mtx[2][0]);
    f32 z = (mtx[0][2] * mtx[0][2]) + (mtx[1][2] * mtx[1][2]) + (mtx[2][2] * mtx[2][2]);

    if (x > 0.0f) {
        x = fastSqrt(x);
    }

    if (z > 0.0f) {
        z = fastSqrt(z);
    }

    Vec vec = {0.0f, -mtx[2][1], mtx[1][1]};
    NebulaVecNormalize(&vec, &vec);

    mtx[0][0] = x;
    mtx[0][2] = 0.0f;
    mtx[1][0] = 0.0f;

    mtx[1][2] = vec.y * z;
    mtx[2][0] = 0.0f;
    mtx[2][2] = vec.z * z;
}

void Skeleton::translateRotateMtx(const TransformInfo& tx, Mtx dst) {
    translateRotateMtx(tx.mRotation.x,tx.mRotation.y,tx.mRotation.z,
        tx.mTranslate.x,tx.mTranslate.y,tx.mTranslate.z,dst);
}

void Skeleton::translateRotateMtx(f32 rx, f32 ry, f32 rz, f32 tx, f32 ty, f32 tz, Mtx dst) {
#if defined(NEBULA_PS3)
    if(smg_animation_matrix(rx,ry,rz,&dst[0][0])){dst[0][3]=tx;dst[1][3]=ty;dst[2][3]=tz;return;}
#endif

#if defined(NEBULA_PS3)
    // Rest rotations and translation-only tracks share this value cache. No
    // skeleton pointers, animation time, callbacks or world transforms are cached.
    struct Rotation {u32 valid;f32 angles[3];Mtx matrix;};
    static Rotation cache[512];
    const f32 angles[3]={rx,ry,rz};u32 bits[3];memcpy(bits,angles,12);
    const u32 hash=(bits[0]*2654435761u)^(bits[1]*2246822519u)^(bits[2]*3266489917u);
    Rotation *entry=&cache[(hash^(hash>>16))&511];
    if(entry->valid && !memcmp(entry->angles,angles,12)) {
        NebulaMtxCopy(entry->matrix,dst);
        dst[0][3]=tx;dst[1][3]=ty;dst[2][3]=tz;return;
    }
#endif

    f32 cxsz;
    f32 sxcz;

    f32 sine[3], cosine[3];
    NebulaSinCos3(rx, ry, rz, sine, cosine);
    const f32 sx = sine[0], sy = sine[1], sz = sine[2];
    const f32 cx = cosine[0], cy = cosine[1], cz = cosine[2];

    dst[2][0] = -sy;
    dst[0][0] = cz * cy;
    dst[1][0] = sz * cy;
    dst[2][1] = cy * sx;
    dst[2][2] = cy * cx;

    cxsz = cx * sz;
    sxcz = sx * cz;
    dst[0][1] = sxcz * sy - cxsz;
    dst[1][2] = cxsz * sy - sxcz;

    cxsz = sx * sz;
    sxcz = cx * cz;
    dst[0][2] = sxcz * sy + cxsz;
    dst[1][1] = cxsz * sy + sxcz;

    dst[0][3] = tx;
    dst[1][3] = ty;
    dst[2][3] = tz;
#if defined(NEBULA_PS3)
    memcpy(entry->angles,angles,12);NebulaMtxCopy(dst,entry->matrix);entry->valid=1;
#endif
}

void textureMtx(const TextureTransform& srt, const Vec& center, Mtx dst) {
    f32 sr, cr;
    NebulaSinCos(srt.mRotation, &sr, &cr);

    f32 cx = srt.mScaleX * cr;
    f32 sx = srt.mScaleX * sr;
    f32 sy = srt.mScaleY * sr;
    f32 cy = srt.mScaleY * cr;

    dst[0][0] = cx;
    dst[0][1] = -sx;
    dst[0][2] = (-cx * center.x + sx * center.y) + center.x + srt.mTranslationX;

    dst[1][0] = sy;
    dst[1][1] = cy;
    dst[1][2] = (-sy * center.x - cy * center.y) + center.y + srt.mTranslationY;

    dst[0][3] = dst[1][3] = dst[2][0] = dst[2][1] = dst[2][3] = 0.0f;
    dst[2][2] = 1.0f;
}

void textureMtxOld(const TextureTransform& srt, const Vec& center, Mtx dst) {
    f32 sr, cr;
    NebulaSinCos(srt.mRotation, &sr, &cr);

    f32 cx = srt.mScaleX * cr;
    f32 sx = srt.mScaleX * sr;
    f32 sy = srt.mScaleY * sr;
    f32 cy = srt.mScaleY * cr;

    dst[0][0] = cx;
    dst[0][1] = -sx;
    dst[0][3] = (-cx * center.x + sx * center.y) + center.x + srt.mTranslationX;

    dst[1][0] = sy;
    dst[1][1] = cy;
    dst[1][3] = (-sy * center.x - cy * center.y) + center.y + srt.mTranslationY;

    dst[0][2] = dst[1][2] = dst[2][0] = dst[2][1] = dst[2][3] = 0.0f;
    dst[2][2] = 1.0f;
}

void textureMtxMaya(const TextureTransform& srt, Mtx dst) {
    f32 sr, cr;
    NebulaSinCos(srt.mRotation, &sr, &cr);
    f32 tx = srt.mTranslationX - cNum_textureMtxMaya_f1;
    f32 ty = srt.mTranslationY - cNum_textureMtxMaya_f2;

    dst[0][0] = srt.mScaleX * cr;
    dst[0][1] = srt.mScaleY * sr;
    dst[0][2] = tx * cr - sr * (ty + srt.mScaleY) + cNum_textureMtxMaya_f3;

    dst[1][0] = -srt.mScaleX * sr;
    dst[1][1] = srt.mScaleY * cr;
    dst[1][2] = -tx * sr - cr * (ty + srt.mScaleY) + cNum_textureMtxMaya_f4;

    dst[0][3] = dst[1][3] = dst[2][0] = dst[2][1] = dst[2][3] = 0.0f;
    dst[2][2] = 1.0f;
}

void textureMtxMayaOld(const TextureTransform& srt, Mtx dst) {
    f32 sr, cr;
    NebulaSinCos(srt.mRotation, &sr, &cr);
    f32 tx = srt.mTranslationX - cNum_textureMtxMayaOld_f1;
    f32 ty = srt.mTranslationY - cNum_textureMtxMayaOld_f2;

    dst[0][0] = srt.mScaleX * cr;
    dst[0][1] = srt.mScaleY * sr;
    dst[0][3] = tx * cr - sr * (ty + srt.mScaleY) + cNum_textureMtxMayaOld_f3;

    dst[1][0] = -srt.mScaleX * sr;
    dst[1][1] = srt.mScaleY * cr;
    dst[1][3] = -tx * sr - cr * (ty + srt.mScaleY) + cNum_textureMtxMayaOld_f4;

    dst[0][2] = dst[1][2] = dst[2][0] = dst[2][1] = dst[2][3] = 0.0f;
    dst[2][2] = 1.0f;
}

// dst = mtx1 (3x4) times mtx2 read as 4x4 (all four of its rows).
void projConcat(Mtx mtx1, Mtx mtx2, Mtx dst) {
#if defined(NEBULA_MATH_PPU_VMX)
    const NebulaPpuV4 b0=nebula_ppu_load4(mtx2[0]),b1=nebula_ppu_load4(mtx2[1]),
        b2=nebula_ppu_load4(mtx2[2]),b3=nebula_ppu_load4(mtx2[3]);
    NebulaPpuV4 result[3];
    for(int i=0;i<3;i++) {
        const NebulaPpuV4 row=nebula_ppu_load4(mtx1[i]);
        result[i]=((__builtin_shufflevector(row,row,0,0,0,0)*b0+
            __builtin_shufflevector(row,row,1,1,1,1)*b1)+
            __builtin_shufflevector(row,row,2,2,2,2)*b2)+
            __builtin_shufflevector(row,row,3,3,3,3)*b3;
    }
    for(int i=0;i<3;i++)nebula_ppu_store4(dst[i],result[i]);
#else

    const f32(*m2)[4] = (const f32(*)[4])mtx2;
    for (int i = 0; i < 3; i++) {
        const f32 a0 = mtx1[i][0], a1 = mtx1[i][1], a2 = mtx1[i][2], a3 = mtx1[i][3];
        for (int j = 0; j < 4; j++) {
            dst[i][j] = a0 * m2[0][j] + a1 * m2[1][j] + a2 * m2[2][j] + a3 * m2[3][j];
        }
    }
#endif
}



