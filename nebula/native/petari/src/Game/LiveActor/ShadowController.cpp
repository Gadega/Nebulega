#include "Game/LiveActor/ShadowController.hpp"
#include "Game/LiveActor/LiveActor.hpp"
#include "Game/LiveActor/ShadowDrawer.hpp"
#include "Game/Map/HitInfo.hpp"
#include "Game/Scene/SceneFunction.hpp"
#include "Game/Util/GravityUtil.hpp"
#include "Game/Util/LiveActorUtil.hpp"
#include "Game/Util/MapUtil.hpp"
#include "Game/Util/ObjUtil.hpp"
#include "Game/Util/SceneUtil.hpp"
#include "Game/Util/StringUtil.hpp"
#include "Game/System/LumaCore.hpp"
#if defined(NEBULA_PS3)
#include "Game/Map/CollisionCategorizedKeeper.hpp"
#include "Game/Map/CollisionDirector.hpp"
#include "Game/Map/CollisionParts.hpp"
#include "Game/Map/KCollision.hpp"
#include <nebula_ps3_rays.h>

// The projections' lines are cast by SPUs. At the end of the animation phase updateController gathers each requested
// shadow's line: the collision parts the keeper would test it against (its own choice of zones and parts, its filters),
// and for each part the line in the part's space up to its grid (KCollisionServer::arrowSetup). The SPUs walk the grids
// and test the prisms with the PPU's arithmetic, bit for bit; the game thread goes on, and whatever reads or writes a
// projection first takes the answers (finishRays): of a shadow's parts the nearest hit, the first of equals, as
// getFirstPolyOnLineCategory picks it.
namespace {
    const u32 cRayJobRoom = 1024;
    const u32 cRayPartRoom = 24;
    // A shadow whose line and whose ground are as they were keeps its answer: the same line (start and span, bit for
    // bit) against the same collision parts in the same places (their matrices' bits) with the collision models' data
    // unchanged (KCollisionServer::sPs3DataEpoch) finds the same polygon. Most shadows are of things that stand still
    // (coins, plants, flowers): with the game thread 6 % faster (the whole-module build) it reached the first shadow
    // 0.6 ms before the two SPUs had cast the frame's rays. opt raykeepoff 1: every ray cast every frame.
    struct KeptRay {
        const ShadowController* mController;
        const void* mFilter;
        HitSensor* mSensor;
        u64 mHash;  // the parts: which, where, with which model
        Vec3f mStart, mSpan, mPos, mNormal;
        u32 mEpoch;
        u8 mPartCount, mDropType, mProjected, mValid;
    };
    const u32 cKeptRayRoom = 1024;
    KeptRay sKeptRay[cKeptRayRoom];
    u32 sRaysKept = 0;

    KeptRay* keptRay(const ShadowController* pController) {
        u32 slot = (static_cast< u32 >(reinterpret_cast< uintptr_t >(pController)) >> 4) * 2654435761u >> 22;
        for (u32 probes = 0; probes < 8; probes++, slot = (slot + 1) & (cKeptRayRoom - 1)) {
            if (sKeptRay[slot].mController == pController || sKeptRay[slot].mController == nullptr) {
                return &sKeptRay[slot];
            }
        }
        return nullptr;
    }

    u64 hashParts(CollisionParts** pParts, u32 count) {
        u64 hash = 1469598103934665603ull;
        for (u32 i = 0; i < count; i++) {
            const CollisionParts* p = pParts[i];
            u32 words[24];
            memcpy(words, &p->mBaseMatrix, 48);
            memcpy(words + 12, &p->mInvBaseMatrix, 48);
            for (u32 k = 0; k < 24; k++) {
                hash = (hash ^ words[k]) * 1099511628211ull;
            }
            hash = (hash ^ static_cast< u64 >(reinterpret_cast< uintptr_t >(p))) * 1099511628211ull;
            hash = (hash ^ static_cast< u64 >(reinterpret_cast< uintptr_t >(p->mServer->mFile))) * 1099511628211ull;
            hash = (hash ^ static_cast< u64 >(reinterpret_cast< uintptr_t >(p->mHitSensor))) * 1099511628211ull;
        }
        return hash;
    }

    struct PendingShadow {
        ShadowController* mController;
        u32 mFirstJob;
        u32 mJobCount;
        KeptRay* mKept;  // where the answer is kept (its key written when the ray was gathered), or nullptr
    };
    RayJob sRayJobs[cRayJobRoom] __attribute__((aligned(128)));
    CollisionParts* sRayParts[cRayJobRoom];
    PendingShadow sPending[0x400];
    u32 sPendingCount = 0;
    u32 sRayJobCount = 0;
    bool sRaysFlying = false;

    inline void joinRays() {
        if (sRaysFlying) {
            ShadowControllerHolder::finishRays();
        }
    }
}  // namespace

bool ShadowController::gatherProjection() {
    if (!isCalcCollision()) {
        return true;
    }

    if (sPendingCount == ARRAY_SIZEU(sPending)) {
        return false;
    }

    Vec3f position;
    getDropPos(&position);
    Vec3f direction;
    getDropDir(&direction);
    position -= direction * mStartOffset;

    const Vec3f line = direction * (mDropLength + mStartOffset);
    CollisionCategorizedKeeper* keeper = MR::getCollisionDirector()->getCategoryKeeper(mDropType == DropType::Map ? 0 : 2);
    CollisionParts* parts[cRayPartRoom];
    const u32 partCount = keeper->gatherStrikeLineParts(position, line, mCollisionPartsFilter, parts, cRayPartRoom);
    if (partCount > cRayPartRoom || sRayJobCount + partCount > cRayJobRoom) {
        return false;
    }

    KeptRay* pKept = smg_shadow_ray_kept() && partCount <= 8 ? keptRay(this) : nullptr;
    if (pKept != nullptr) {
        const u64 hash = hashParts(parts, partCount);
        if (pKept->mController == this && pKept->mValid && pKept->mEpoch == KCollisionServer::sPs3DataEpoch && pKept->mHash == hash &&
            pKept->mPartCount == partCount && pKept->mDropType == static_cast< u8 >(mDropType) && pKept->mFilter == mCollisionPartsFilter &&
            memcmp(&pKept->mStart, &position, sizeof(position)) == 0 && memcmp(&pKept->mSpan, &line, sizeof(line)) == 0) {
            mIsProjected = pKept->mProjected != 0;
            if (mIsProjected) {
                mProjectionPos = pKept->mPos;
                mProjectionNormal = pKept->mNormal;
                mProjectedSensor = pKept->mSensor;
            } else {
                mProjectedSensor = nullptr;
            }
            if (mCollisionCalc == CollisionCalc::Once) {
                mCollisionCount++;
            }
            sRaysKept++;
            return true;
        }
        pKept->mController = this;
        pKept->mValid = 0;
        pKept->mFilter = mCollisionPartsFilter;
        pKept->mHash = hash;
        pKept->mStart = position;
        pKept->mSpan = line;
        pKept->mEpoch = KCollisionServer::sPs3DataEpoch;
        pKept->mPartCount = static_cast< u8 >(partCount);
        pKept->mDropType = static_cast< u8 >(mDropType);
    }

    PendingShadow& pending = sPending[sPendingCount];
    pending.mController = this;
    pending.mFirstJob = sRayJobCount;
    pending.mKept = pKept;
    const f32 length = line.length();

    for (u32 i = 0; i < partCount; i++) {
        CollisionParts* pParts = parts[i];
        // CollisionParts::checkStrikeLine
        Vec3f localPos;
        Vec3f localDirection;
        pParts->mInvBaseMatrix.mult(position, localPos);
        pParts->mInvBaseMatrix.mult(position + line, localDirection);
        localDirection = localDirection - localPos;
        KCollisionServer::ArrowStart start;
        if (!pParts->mServer->arrowSetup(localPos, localDirection, &start)) {
            continue;
        }

        RayJob& job = sRayJobs[sRayJobCount];
        sRayParts[sRayJobCount] = pParts;
        sRayJobCount++;
        job.origin[0] = localPos.x, job.origin[1] = localPos.y, job.origin[2] = localPos.z;
        job.rdir[0] = localDirection.x, job.rdir[1] = localDirection.y, job.rdir[2] = localDirection.z;
        job.dir[0] = start.mDir.x, job.dir[1] = start.mDir.y, job.dir[2] = start.mDir.z;
        job.hit[0] = start.mHitPoint.x, job.hit[1] = start.mHitPoint.y, job.hit[2] = start.mHitPoint.z;
        job.length = start.mLength;
        job.startT = start.mStartT;
        job.worldLength = length;
        job.file = (u32)(uintptr_t)pParts->mServer->mFile;
        job.cell[0] = start.mCell[0], job.cell[1] = start.mCell[1], job.cell[2] = start.mCell[2];
        job.prism = 0;
        job.status = 0;
    }

    pending.mJobCount = sRayJobCount - pending.mFirstJob;
    sPendingCount++;
    return true;
}

void ShadowControllerHolder::finishRays(bool apply) {
    if (!sRaysFlying) {
        return;
    }

    sRaysFlying = false;
    const bool answered = smg_rays_join() != 0;
    const u32 pendingCount = sPendingCount;
    sPendingCount = 0;
    sRayJobCount = 0;
    if (!apply) {
        return;
    }

    const bool checking = smg_rays_checking() != 0;
    u32 differ = 0;

    for (u32 i = 0; i < pendingCount; i++) {
        const PendingShadow& pending = sPending[i];
        ShadowController* c = pending.mController;
        bool trusted = answered;
        s32 nearest = -1;
        f32 minDistance = 1000000.0f;  // getFirstPolyOnLineCategory.f1

        for (u32 k = pending.mFirstJob; trusted && k < pending.mFirstJob + pending.mJobCount; k++) {
            const RayJob& job = sRayJobs[k];
            if (job.status != 0) {
                trusted = false;
            } else if (job.prism != 0 && minDistance > job.depth) {
                nearest = k;
                minDistance = job.depth;
            }
        }

        if (!trusted) {
            c->updateProjection();
            continue;
        }
        KeptRay* pKept = pending.mKept;

        if (nearest >= 0) {
            const RayJob& job = sRayJobs[nearest];
            CollisionParts* pParts = sRayParts[nearest];
            const Vec3f localPos(job.origin[0], job.origin[1], job.origin[2]);
            const Vec3f localDirection(job.rdir[0], job.rdir[1], job.rdir[2]);
            Vec3f hitPos(localPos + localDirection * job.dist);
            pParts->mBaseMatrix.mult(hitPos, hitPos);
            Triangle triangle;
            triangle.fillData(pParts, job.prism - 1, pParts->mHitSensor);
            c->mProjectionPos = hitPos;
            c->mIsProjected = true;
            c->mProjectedSensor = triangle.getSensor();
            c->mProjectionNormal.set(*triangle.getNormal(0));
        } else {
            c->mIsProjected = false;
            c->mProjectedSensor = nullptr;
        }

        if (checking) {
            const Vec3f pos(c->mProjectionPos);
            const Vec3f normal(c->mProjectionNormal);
            const bool projected = c->mIsProjected;
            HitSensor* sensor = c->mProjectedSensor;
            const s32 count = c->mCollisionCount;
            c->updateProjection();
            c->mCollisionCount = count;
            if (projected != c->mIsProjected || sensor != c->mProjectedSensor ||
                (projected && (memcmp(&pos, &c->mProjectionPos, sizeof(pos)) != 0 || memcmp(&normal, &c->mProjectionNormal, sizeof(normal)) != 0))) {
                differ++;
            }
        }

        if (pKept != nullptr && pKept->mController == c) {
            pKept->mProjected = c->mIsProjected ? 1 : 0;
            pKept->mPos = c->mProjectionPos;
            pKept->mNormal = c->mProjectionNormal;
            pKept->mSensor = c->mProjectedSensor;
            pKept->mValid = 1;
        }

        if (c->mCollisionCalc == ShadowController::CollisionCalc::Once) {
            c->mCollisionCount++;
        }
    }

    if (sRaysKept != 0) {
        smg_rays_kept(sRaysKept);
        sRaysKept = 0;
    }

    if (checking) {
        smg_rays_checked(pendingCount, differ);
    }
}

HitSensor* ShadowController::getProjectedSensor() const {
    joinRays();
    return mProjectedSensor;
}
#define SMG_JOIN_RAYS() joinRays()
#else
#define SMG_JOIN_RAYS()
#endif

#if defined(NEBULA_PS3)
// A shadow whose drop point stands still asks the gravity field the same question every frame: 0.7 ms a frame of the
// animation step in Honeyhive, most of it for coins, plants and flowers (profile, 2026-12-19). The answer is kept while
// the point, the mode and the direction itself are as they were. The field can change under a point that stands still
// (a gravity switched on, a planet that moves): every eighth frame, by turns, a kept direction is worked out again
// anyway, and one that comes out different makes all of them be worked out again (sGravityEpoch). So a kept direction
// is at most eight frames behind a change of the field. Shadows only: nothing of the game reads these.
// opt shadowgravoff 1: every direction every frame.
namespace {
    u32 sGravityEpoch = 1;
    u32 sGravityFrame = 0;
    u32 sGravityTurn = 0;
    // What was kept, by controller (beside the class: its layout is the reflection tables' too). Emptied with the scene.
    struct KeptGravity {
        const ShadowController* mController;
        bool mShadowMode;
        u32 mEpoch;
        Vec3f mPos;
        Vec3f mResult;
    };
    const u32 cKeptGravityRoom = 2048;
    KeptGravity sKeptGravity[cKeptGravityRoom];

    KeptGravity* keptGravity(const ShadowController* pController) {
        u32 slot = (static_cast< u32 >(reinterpret_cast< uintptr_t >(pController)) >> 4) * 2654435761u >> 21;
        for (u32 probes = 0; probes < 8; probes++, slot = (slot + 1) & (cKeptGravityRoom - 1)) {
            if (sKeptGravity[slot].mController == pController || sKeptGravity[slot].mController == nullptr) {
                return &sKeptGravity[slot];
            }
        }
        return nullptr;
    }
}  // namespace
#endif

#if defined(NEBULA_PS3)
static void resetKeptGravity() {
    memset(sKeptGravity, 0, sizeof(sKeptGravity));
    memset(sKeptRay, 0, sizeof(sKeptRay));
}
#endif

ShadowControllerHolder::ShadowControllerHolder() : NameObj("影管理"), mControllers(), mRequested() {
#if defined(NEBULA_PS3)
    resetKeptGravity();
#endif
    lumacore::setClass(this, lumacore::kClassId< ShadowControllerHolder >);
    mControllers.init(0x500);
    mRequested.init(0x400);
    MR::connectToScene(this, MR::MovementType_ShadowControllerHolder, MR::CalcAnimType_None, MR::DrawBufferType_None, MR::DrawType_None);
}

ShadowController::ShadowController(LiveActor* pActor, const char* pName)
    : mActor(pActor), mName(pName), mGroupName(""), mDrawer(), mProjectedSensor(), mCollisionPartsFilter(), mHostMtx(), mDropPos(), mDropMtx(),
      mDropOffset(0.0f, 0.0f, 0.0f), mDropDir(), mDropDirection(0.0f, -1.0f, 0.0f), mProjPos(), mProjNorm(), mProjectionPos(0.0f, 0.0f, 0.0f),
      mProjectionNormal(0.0f, 1.0f, 0.0f), mStartOffset(50.0f), mDropLength(), mCollisionCalc(CollisionCalc::On), mCollisionCount(),
      mDropGravity(DropGravity::None), mDropType(DropType::Map), mVisibility(Visibility::SyncHost), mIsProjected(), mIsRequested(),
      mIsFollowHostScale(), mIsValid(true) {
    MR::createSceneObj(SceneObj_ShadowControllerHolder);
    MR::addShadowController(this);
}

void ShadowControllerHolder::movement() {
    updateController();
}

void ShadowControllerHolder::initAfterPlacement() {
    SMG_JOIN_RAYS();
    const s32 count = mControllers.size();
    for (s32 i = 0; i < count; i++) {
        mControllers[i]->updateDirection();
        mControllers[i]->updateProjection();
    }
}

void ShadowControllerHolder::updateController() {
    const s32 count = mRequested.size();
#if defined(NEBULA_PS3)
    SMG_JOIN_RAYS();
    sGravityFrame++;
    sGravityTurn = 0;
    if (smg_rays_ready()) {
        for (s32 i = 0; i < count; i++) {
            ShadowController* c = mRequested[i];
            if (c->isDraw()) {
                c->updateDirection();
                if (!c->gatherProjection()) {
                    c->updateProjection();
                }
            }
            c->mIsRequested = false;
        }

        mRequested.clear();
        if (sRayJobCount != 0 && smg_rays_dispatch(sRayJobs, sRayJobCount, KCollisionServer::sPs3DataEpoch)) {
            sRaysFlying = true;
        } else {
            // Nothing to walk (no line reaches a grid), or the SPUs are gone: the answers are made here.
            const u32 pendingCount = sPendingCount;
            const bool walked = sRayJobCount == 0;
            sPendingCount = 0;
            sRayJobCount = 0;
            for (u32 i = 0; i < pendingCount; i++) {
                ShadowController* c = sPending[i].mController;
                if (walked) {
                    c->mIsProjected = false;
                    c->mProjectedSensor = nullptr;
                    if (c->mCollisionCalc == ShadowController::CollisionCalc::Once) {
                        c->mCollisionCount++;
                    }
                } else {
                    c->updateProjection();
                }
            }
        }
        return;
    }
#endif
    for (s32 i = 0; i < count; i++) {
        mRequested[i]->update();
    }

    mRequested.clear();
}

ShadowControllerList::ShadowControllerList(LiveActor* pActor, u32 listCount) : mShadowList(), mHost(pActor) {
    mShadowList.init(listCount);
}

void ShadowControllerList::addController(ShadowController* pController) {
    mShadowList.push_back(pController);
}

u32 ShadowControllerList::getControllerCount() const {
    return mShadowList.size();
}

ShadowController* ShadowControllerList::getController(u32 idx) const {
    return mShadowList[idx];
}

ShadowController* ShadowControllerList::getController(const char* pName) const {
    if (mShadowList.size() == 1) {
        return mShadowList[0];
    }

    for (u32 i = 0; i < mShadowList.size(); i++) {
        if (MR::isEqualString(pName, mShadowList[i]->mName)) {
            return mShadowList[i];
        }
    }

    return nullptr;
}

void ShadowControllerList::resetCalcCount() {
    for (u32 i = 0; i < mShadowList.size(); i++) {
        mShadowList[i]->mCollisionCount = 0;
    }
}

void ShadowControllerList::requestCalc() {
    for (u32 i = 0; i < mShadowList.size(); i++) {
        mShadowList[i]->requestCalc();
    }
}

void ShadowController::requestCalc() {
    if (!mIsRequested) {
        mIsRequested = true;
        MR::getSceneObj< ShadowControllerHolder >(SceneObj_ShadowControllerHolder)->mRequested.push_back(this);
    }
}

void ShadowController::update() {
    if (isDraw()) {
        updateDirection();
        updateProjection();
    }

    mIsRequested = false;
}


void ShadowController::updateDirection() {
    if (!isCalcGravity()) {
        return;
    }

    Vec3f position;
    getDropPos(&position);
#if defined(NEBULA_PS3)
    const bool shadowMode = isCalcShadowGravity();
    KeptGravity* pKept = keptGravity(this);
    const bool same = pKept != nullptr && pKept->mController == this && pKept->mEpoch == sGravityEpoch && pKept->mShadowMode == shadowMode &&
                      memcmp(&position, &pKept->mPos, sizeof(position)) == 0 && memcmp(&mDropDirection, &pKept->mResult, sizeof(mDropDirection)) == 0;
    if (same && smg_shadow_gravity_kept() && ((sGravityFrame + sGravityTurn++) & 7u) != 0) {
        return;
    }
#endif
    Vec3f previousDirection(mDropDirection);
    if (!isCalcShadowGravity() || !MR::calcDropShadowVectorOrZero(mActor, position, &mDropDirection, nullptr, 0)) {
        if (!MR::calcGravityVectorOrZero(mActor, position, &mDropDirection, nullptr, 0)) {
            mDropDirection = previousDirection;
        }
    }
#if defined(NEBULA_PS3)
    if (same && memcmp(&previousDirection, &mDropDirection, sizeof(mDropDirection)) != 0) {
        sGravityEpoch++;  // the field changed under a point that stood still
    }

    if (pKept != nullptr) {
        pKept->mController = this;
        pKept->mShadowMode = shadowMode;
        pKept->mEpoch = sGravityEpoch;
        pKept->mPos = position;
        pKept->mResult = mDropDirection;
    }
#endif
}

void ShadowController::updateProjection() {
    SMG_JOIN_RAYS();
    if (!isCalcCollision()) {
        return;
    }

    Triangle triangle;
    Vec3f position;
    getDropPos(&position);
    Vec3f direction;
    getDropDir(&direction);
    position -= direction * mStartOffset;

    const Vec3f line = direction * (mDropLength + mStartOffset);
    if (mDropType == DropType::Map) {
        mIsProjected = MR::getFirstPolyOnLineToMap(&mProjectionPos, &triangle, position, line, mCollisionPartsFilter, nullptr);
    } else {
        mIsProjected = MR::getFirstPolyOnLineToWaterSurface(&mProjectionPos, &triangle, position, line, mCollisionPartsFilter, nullptr);
    }

    if (mIsProjected) {
        mProjectedSensor = triangle.getSensor();
        mProjectionNormal.set(*triangle.getNormal(0));
    } else {
        mProjectedSensor = nullptr;
    }

    if (mCollisionCalc == CollisionCalc::Once) {
        mCollisionCount++;
    }
}

ShadowDrawer* ShadowController::getShadowDrawer() {
    return mDrawer;
}

LiveActor* ShadowController::getHost() const {
    return mActor;
}

void ShadowController::setShadowDrawer(ShadowDrawer* pDrawer) {
    mDrawer = pDrawer;
    pDrawer->setShadowController(this);
}

void ShadowController::getDropPos(Vec3f* pOut) const {
    if (mDropPos != nullptr) {
        pOut->set(*mDropPos);
    } else if (mDropMtx != nullptr) {
        NebulaMtxMultVec(mDropMtx, (const Vec*)&mDropOffset, (Vec*)pOut);
    } else {
        pOut->set(mDropOffset);
    }
}

void ShadowController::getDropDir(Vec3f* pOut) const {
    pOut->set(mDropDir != nullptr ? *mDropDir : mDropDirection);
}

f32 ShadowController::getDropLength() const {
    return mDropLength;
}

void ShadowController::getProjectionPos(Vec3f* pOut) const {
    SMG_JOIN_RAYS();
    pOut->set(mProjPos != nullptr ? *mProjPos : mProjectionPos);
}

void ShadowController::getProjectionNormal(Vec3f* pOut) const {
    SMG_JOIN_RAYS();
    pOut->set(mProjNorm != nullptr ? *mProjNorm : mProjectionNormal);
}

// -1 with no projection; 0 when the projection is behind the drop point.
f32 ShadowController::getProjectionLength() const {
    SMG_JOIN_RAYS();
    if (!mIsProjected) {
        return -1.0f;
    }

    Vec3f position;
    getDropPos(&position);
    Vec3f direction;
    getDropDir(&direction);
    Vec3f difference(mProjectionPos);
    difference -= position;
    if (direction.dot(difference) < 0.0f) {
        return 0.0f;
    }

    return position.distance(mProjectionPos);
}

bool ShadowController::isProjected() const {
    SMG_JOIN_RAYS();
    return mIsProjected;
}

bool ShadowController::isDraw() const {
    if (!mIsValid) {
        return false;
    }

    // An actor that isn't there has no shadow, whatever its table says: the hungry Lumas of the Observatory wait dead until
    // their time comes, and their tables keep the shadow apart from the actor.
    if (mActor->mFlag.mIsDead) {
        return false;
    }

    switch (mVisibility) {
    case Visibility::Always:
        return true;
    case Visibility::UnlessHidden:
        return !mActor->mFlag.mIsHiddenModel;
    case Visibility::SyncHost:
        break;
    }

    return MR::isValidDraw(mActor);
}

bool ShadowController::isCalcCollision() const {
    switch (mCollisionCalc) {
    case CollisionCalc::Off:
        return false;
    case CollisionCalc::Once:
        return mCollisionCount < 1;
    case CollisionCalc::On:
        break;
    }

    return true;
}

bool ShadowController::isCalcGravity() const {
    return mDropGravity != DropGravity::None;
}

bool ShadowController::isCalcShadowGravity() const {
    return mDropGravity == DropGravity::ShadowGravity;
}

void ShadowController::setGroupName(const char* pName) {
    mGroupName = pName;
}

void ShadowController::setDropPosPtr(const Vec3f* pDropPos) {
    mDropPos = pDropPos;
    mDropMtx = nullptr;
}

void ShadowController::setDropPosMtxPtr(MtxPtr pMtx, const Vec3f& rOffset) {
    mHostMtx = pMtx;
    mDropPos = nullptr;
    mDropMtx = pMtx;
    mDropOffset.set(rOffset);
}

void ShadowController::setDropPosFix(const Vec3f& rPos) {
    mDropOffset.set(rPos);
    mDropPos = nullptr;
    mDropMtx = nullptr;
}

void ShadowController::setDropDirPtr(const Vec3f* pDropDir) {
    mDropDir = pDropDir;
    mDropGravity = DropGravity::None;
}

void ShadowController::setProjectionPtr(const Vec3f* pPosition, const Vec3f* pNormal) {
    SMG_JOIN_RAYS();
    mProjPos = pPosition;
    mProjNorm = pNormal;
    mCollisionCalc = CollisionCalc::Off;
    mIsProjected = true;
    mProjectedSensor = nullptr;
}

void ShadowController::setDropDirFix(const Vec3f& rDirection) {
    mDropDirection.set(rDirection);
    mDropDir = nullptr;
    mDropGravity = DropGravity::None;
}

void ShadowController::setDropLength(f32 len) {
    mDropLength = len;
}

void ShadowController::setDropStartOffset(f32 offs) {
    mStartOffset = offs;
}

void ShadowController::setDropTypeNormal() {
    mDropType = DropType::Map;
}

void ShadowController::setDropTypeSurface() {
    mDropType = DropType::WaterSurface;
}

void ShadowController::setProjectionFix(const Vec3f& rPosition, const Vec3f& rNormal, bool projected) {
    SMG_JOIN_RAYS();
    mProjectionPos.set(rPosition);
    mProjectionNormal.set(rNormal);
    mIsProjected = projected;
    mProjectedSensor = nullptr;
}

void ShadowController::onCalcCollision() {
    mCollisionCalc = CollisionCalc::On;
}

void ShadowController::offCalcCollision() {
    mCollisionCalc = CollisionCalc::Off;
}

void ShadowController::onCalcCollisionOneTime() {
    mCollisionCalc = CollisionCalc::Once;
    mCollisionCount = 0;
}

void ShadowController::onCalcDropGravity() {
    mDropDirection.set(0.0f, 1.0f, 0.0f);
    mDropDir = nullptr;
    mDropGravity = DropGravity::Gravity;
}

void ShadowController::onCalcDropGravityOneTime() {
    onCalcDropGravity();
}

void ShadowController::offCalcDropGravity() {
    mDropGravity = DropGravity::None;
}

void ShadowController::onCalcDropPrivateGravity() {
    mDropDirection.set(0.0f, 1.0f, 0.0f);
    mDropDir = nullptr;
    mDropGravity = DropGravity::ShadowGravity;
}

void ShadowController::onCalcDropPrivateGravityOneTime() {
    onCalcDropPrivateGravity();
}

void ShadowController::offCalcDropPrivateGravity() {
    mDropGravity = DropGravity::None;
}

void ShadowController::setCollisionPartsFilter(CollisionPartsFilterBase* pBase) {
    mCollisionPartsFilter = pBase;
}

void ShadowController::onFollowHostScale() {
    mIsFollowHostScale = true;
}

void ShadowController::offFollowHostScale() {
    mIsFollowHostScale = false;
}

bool ShadowController::isFollowHostScale() const {
    return mIsFollowHostScale;
}

void ShadowController::onVisibleSyncHost() {
    mVisibility = Visibility::SyncHost;
}

void ShadowController::offVisibleSyncHost() {
    mVisibility = Visibility::Always;
}

void ShadowController::offVisibleSyncHostUnlessHidden() {
    mVisibility = Visibility::UnlessHidden;
}

void ShadowController::validate() {
    mIsValid = true;
}

void ShadowController::invalidate() {
    mIsValid = false;
}

namespace MR {
    void addShadowController(ShadowController* pController) {
        getSceneObj< ShadowControllerHolder >(SceneObj_ShadowControllerHolder)->mControllers.push_back(pController);
    }

    void requestCalcActorShadowAppear(LiveActor* pActor) {
        if (!isInitializeStatePlacementSomething()) {
            if (pActor->mShadowControllerList) {
                pActor->mShadowControllerList->resetCalcCount();
            }

            requestCalcActorShadow(pActor);
        }
    }

    void requestCalcActorShadow(LiveActor* pActor) {
        if (pActor->mShadowControllerList) {
            pActor->mShadowControllerList->requestCalc();
        }
    }
};  // namespace MR

ShadowControllerHolder::~ShadowControllerHolder() {
#if defined(NEBULA_PS3)
    finishRays(false);
    memset(sKeptGravity, 0, sizeof(sKeptGravity));
#endif
}
