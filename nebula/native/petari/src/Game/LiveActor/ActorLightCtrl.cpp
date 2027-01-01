#include "Game/LiveActor/ActorLightCtrl.hpp"
#include "Game/Map/LightFunction.hpp"
#include "Game/NameObj/NameObjExecuteHolder.hpp"
#include "Game/System/DrawBuffer.hpp"
#include "Game/Util.hpp"

ActorLightCtrl::ActorLightCtrl(const LiveActor* pActor)
    : mActor(pActor), mLightType(-1), mDrawBuffer(), mHasFixedType(), mAreaLightInf(), mLightID(), mBlendFrom(), mInterpolate(-1), mBlendStep(-1) {
}

void ActorLightCtrl::init(int lightType, bool /* unused */) {
    if (lightType >= 0) {
        mLightType = lightType;
        mHasFixedType = true;
    }

    initActorLightInfo();
    tryFindNewAreaLight(false);
    mAreaLightInf = LightFunction::getAreaLightInfo(mLightID);
    mLightInfo = *getTargetActorLight(mAreaLightInf);
}

void ActorLightCtrl::update(bool direct) {
    if (!MR::isHiddenModel(mActor)) {
        tryFindNewAreaLight(direct);
        updateLightBlend();
    }
}

void ActorLightCtrl::loadLight() const {
    if (mAreaLightInf) {
        if (mBlendFrom) {
            LightFunction::loadActorLightInfo(&mLightInfo);
        } else {
            LightFunction::loadActorLightInfo(getTargetActorLight(mAreaLightInf));
        }
    }
}

void ActorLightCtrl::reset() {
    mLightID.clear();

    if (LightFunction::tryFindNewAreaLightID(mActor->mPosition, &mLightID)) {
        resetCurrentLightInfo();
        mBlendFrom = nullptr;
        mLightInfo = *getTargetActorLight(mAreaLightInf);
    }

    mAreaLightInf = LightFunction::getAreaLightInfo(mLightID);

    if (!mHasFixedType) {
        mDrawBuffer->resetLightSort(this);
    }
}

// Packets share a light run (one load for all) only when both lights load the same thing: a blending light loads its
// own mix, so neither side may be blending (a packet joining a blending head took its mix and popped when the blend
// ended), and the area light's entry is picked by the type.
bool ActorLightCtrl::isSameLight(const ActorLightCtrl* pLight) const {
    if (mBlendFrom || pLight->mBlendFrom) {
        return false;
    }

    return mAreaLightInf == pLight->mAreaLightInf && mLightType == pLight->mLightType;
}

const ActorLightInfo* ActorLightCtrl::getActorLight() const {
    if (mBlendFrom) {
        return &mLightInfo;
    }

    return getTargetActorLight(mAreaLightInf);
}

void ActorLightCtrl::initActorLightInfo() {
    if (mHasFixedType) {
        return;
    }

    MR::findActorLightInfo(mActor);
    return;
}

#if defined(NEBULA_PS3)
#include <nebula_ps3_rays.h>
// An actor that stands still asks the light areas the same question every frame (0.5 ms a frame of the update step in
// Honeyhive, profile 2026-12-19). While its position is as it was when the areas last said "no new light", it asks
// again only every eighth frame; an area switched on or off over a standing actor is so seen at most eight frames late.
// opt lightkeepoff 1: every actor every frame. Kept beside the class (its layout is the reflection tables' too).
namespace {
    struct KeptLight {
        const ActorLightCtrl* mCtrl;
        Vec3f mPos;
        u32 mAge;
    };
    const u32 cKeptLightRoom = 2048;
    KeptLight sKeptLight[cKeptLightRoom];

    KeptLight* keptLight(const ActorLightCtrl* pCtrl) {
        u32 slot = (static_cast< u32 >(reinterpret_cast< uintptr_t >(pCtrl)) >> 4) * 2654435761u >> 21;
        for (u32 probes = 0; probes < 8; probes++, slot = (slot + 1) & (cKeptLightRoom - 1)) {
            if (sKeptLight[slot].mCtrl == pCtrl || sKeptLight[slot].mCtrl == nullptr) {
                return &sKeptLight[slot];
            }
        }
        return nullptr;
    }
}  // namespace
#endif

void ActorLightCtrl::tryFindNewAreaLight(bool isImmediate) {
#if defined(NEBULA_PS3)
    KeptLight* pKept = smg_light_kept() ? keptLight(this) : nullptr;
    if (pKept != nullptr && pKept->mCtrl == this && memcmp(&pKept->mPos, &mActor->mPosition, sizeof(Vec3f)) == 0 && ++pKept->mAge < 8) {
        return;
    }

    const bool found = LightFunction::tryFindNewAreaLightID(mActor->mPosition, &mLightID);
    if (pKept != nullptr) {
        if (found) {
            pKept->mCtrl = nullptr;  // a new light: asked again next frame
            pKept->mAge = 0;
        } else {
            if (pKept->mCtrl != this) {
                pKept->mAge = (static_cast< u32 >(reinterpret_cast< uintptr_t >(this)) >> 6) & 7u;  // the turns spread over the frames
            } else {
                pKept->mAge = 0;
            }
            pKept->mCtrl = this;
            pKept->mPos = mActor->mPosition;
        }
    }

    if (found) {
#else
    if (LightFunction::tryFindNewAreaLightID(mActor->mPosition, &mLightID)) {
#endif
        if (mAreaLightInf != nullptr) {
            // From the light shown now: the old area's, or where a blend still running has got to.
            mBlendStart = *getActorLight();
            mBlendFrom = &mBlendStart;
            mLightInfo = mBlendStart;
        }

        resetCurrentLightInfo();

        if (!mInterpolate || isImmediate) {
            mInterpolate = 0;
            mBlendFrom = nullptr;
            mLightInfo = *getTargetActorLight(mAreaLightInf);
        }

        if (mInterpolate < 0) {
            mInterpolate = LightFunction::getDefaultStepInterpolate();
        }

        if (!mHasFixedType) {
            mDrawBuffer->resetLightSort(this);
        }
    }
}

void ActorLightCtrl::updateLightBlend() {
    if (mBlendFrom) {
        mBlendStep++;

        if (mBlendStep >= mInterpolate) {
            mLightInfo = *getTargetActorLight(mAreaLightInf);
            mBlendFrom = nullptr;
            mBlendStep = -1;

            if (!mHasFixedType) {
                mDrawBuffer->resetLightSort(this);
            }

        } else {
            f32 blend = (f32)mBlendStep / mInterpolate;
            const ActorLightInfo* info = getTargetActorLight(mAreaLightInf);
            LightFunction::blendActorLightInfo(&mLightInfo, *mBlendFrom, *info, blend);
        }
    }
}

void ActorLightCtrl::resetCurrentLightInfo() {
    mAreaLightInf = LightFunction::getAreaLightInfo(mLightID);
    mInterpolate = mAreaLightInf->mInterpolate;
    mLightInfo.mInfo0.mIsFollowCamera = getTargetActorLight(mAreaLightInf)->mInfo0.mIsFollowCamera;
    mLightInfo.mInfo1.mIsFollowCamera = getTargetActorLight(mAreaLightInf)->mInfo1.mIsFollowCamera;
    mBlendStep = 0;
}

const ActorLightInfo* ActorLightCtrl::getTargetActorLight(const AreaLightInfo* pInfo) const {
    s32 type = mLightType;

    if (type == 0) {
        return &pInfo->mPlayerLight;
    } else if (type == 1) {
        return &pInfo->mStrongLight;
    } else if (type == 2) {
        return &pInfo->mWeakLight;
    } else if (type == 3) {
        return &pInfo->mPlanetLight;
    }

    return 0;
}
