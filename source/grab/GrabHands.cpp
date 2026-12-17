#include "GrabHands.h"
#include "GrabAnimations.h"
#include "GrabContext.h"

#include <CAnimBlendClumpData.h>
#include <CTimer.h>
#include <RpHAnimBlendInterpFrame.h>
#include <common.h>
#include <ePedBones.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <span>
#include <vector>

using namespace plugin;

namespace GrabHands
{
    namespace {
        // Where the grab animations hold the hands, in front of the grabber
        constexpr float ANIM_HANDS_FORWARD = 0.352f;
        constexpr float MIN_HOLD_DISTANCE = 0.40f;
        constexpr float MAX_HOLD_DISTANCE = 0.75f;

        // Grip points: halfway up from spine1 to the neck, one on each side
        constexpr float GRIP_HEIGHT = 0.5f;
        constexpr float GRIP_SIDE = 0.09f;
        constexpr float GRIP_SINK = 0.015f;         // the fingers close around cloth

        constexpr float FACE_HEIGHT = 0.04f;        // above the head bone, about the mouth
        constexpr float DEFAULT_FACE_DEPTH = 0.11f; // when the head can't be measured

        constexpr float SURFACE_SAMPLE_STEP = 0.03f;
        constexpr float MIN_SURFACE_DEPTH = 0.03f;  // anything closer is the inside of open clothing

        // The victim holds the grabber's forearms just above the wrist
        constexpr float WRIST_POSITION = 0.9f;      // from elbow to wrist
        constexpr float WRIST_GRIP_RADIUS = 0.055f; // from the bone to the middle of the palm

        constexpr float EASE_OUT_TIME = 0.12f;
        constexpr float MAX_ARM_STRETCH = 0.995f;   // a fully straight arm makes the elbow pop
        constexpr unsigned int FRAME_KEYS_OUTDATED = 0x20; // set while the ped isn't drawn

        // ePedBones calls bone 4 the upper torso, but it is the neck. Bones 201 and up
        // are the belly and breasts, 6 to 8 are parts of the face.
        constexpr int SPINE_TAG = BONE_SPINE1;
        constexpr int NECK_TAG = BONE_UPPERTORSO;
        constexpr int HEAD_TAG = 5;

        struct ArmTags { int upper, fore, hand, fingers; };
        constexpr ArmTags ARM_TAGS[NUM_HANDS] = {
            { BONE_RIGHTSHOULDER, BONE_RIGHTELBOW, BONE_RIGHTWRIST, BONE_RIGHTHAND },
            { BONE_LEFTSHOULDER, BONE_LEFTELBOW, BONE_LEFTWRIST, BONE_LEFTHAND },
        };

        enum class eTarget { NONE, CHEST, FACE, WRIST };

        constexpr int RIGHT = 1 << HAND_RIGHT;
        constexpr int LEFT = 1 << HAND_LEFT;
        constexpr int BOTH = RIGHT | LEFT;
        constexpr float TO_END = 1000.0f;

        // While an animation plays, these hands touch this between start and end. Times
        // are when the hands meet the other ped in the original animation, in seconds.
        struct Contact
        {
            const char* animation;
            int hands;
            eTarget target;
            float start = 0.0f;
            float end = TO_END;
            float easeIn = 0.18f;
        };

        // The first animation in the list that is playing counts, so partial animations
        // have to come before the full-body ones they play on top of.
        constexpr Contact GRABBER_CONTACTS[] = {
            { GrabAnimations::ANIM_GRAB_RELEASE, BOTH, eTarget::CHEST, 0.15f, 0.30f, 0.04f },
            { GrabAnimations::ANIM_GRAB_BREAK, BOTH, eTarget::CHEST, 0.0f, 0.37f },
            { GrabAnimations::ANIM_GRAB_JAB, LEFT, eTarget::CHEST },
            { GrabAnimations::ANIM_GRAB_JAB, RIGHT, eTarget::FACE, 0.32f, 0.42f, 0.05f },
            { GrabAnimations::ANIM_GRAB_JAB, RIGHT, eTarget::CHEST, 0.62f },
            { GrabAnimations::ANIM_GRAB_IDLE, BOTH, eTarget::CHEST },
            { GrabAnimations::ANIM_GRAB, BOTH, eTarget::CHEST, 0.3f },
        };

        constexpr Contact VICTIM_CONTACTS[] = {
            { GrabAnimations::ANIM_GRABBED_BREAK, BOTH, eTarget::NONE },
            { GrabAnimations::ANIM_GRABBED_JAB, BOTH, eTarget::NONE },
            { GrabAnimations::ANIM_GRABBED_IDLE, BOTH, eTarget::WRIST },
            { GrabAnimations::ANIM_GRABBED, BOTH, eTarget::WRIST, 0.9f },
        };

        struct HandState
        {
            float ease = 0.0f;  // 0 = animation, 1 = on the target
            CVector offset{};   // animated hand to target, in the ped's space
        };
        using Hands = std::array<HandState, NUM_HANDS>;
        using Contacts = std::array<const Contact*, NUM_HANDS>;

        Hands s_grabberHands;
        Hands s_victimHands;
        CPed* s_victim = nullptr;   // outlives the grab, for the push that ends it
        VictimShape s_shape;

        float SmoothStep(float x) {
            x = std::clamp(x, 0.0f, 1.0f);
            return x * x * (3.0f - 2.0f * x);
        }

        CVector Rotate(const RwMatrix& m, const CVector& v) {
            return CVector(m.right) * v.x + CVector(m.up) * v.y + CVector(m.at) * v.z;
        }

        // Inverse of Rotate, for matrices without scale
        CVector InverseRotate(const RwMatrix& m, const CVector& v) {
            return CVector(CVector::Dot(m.right, v), CVector::Dot(m.up, v), CVector::Dot(m.at, v));
        }

        RpHAnimHierarchy* GetHierarchy(CPed* ped) {
            return ped && ped->m_pRwClump ? GetAnimHierarchyFromSkinClump(ped->m_pRwClump) : nullptr;
        }

        RwMatrix* GetBone(RpHAnimHierarchy* hier, int tag) {
            const int index = RpHAnimIDGetIndex(hier, tag);
            return index >= 0 ? &RpHAnimHierarchyGetMatrixArray(hier)[index] : nullptr;
        }

        RpGeometry* GetGeometry(CPed* ped) {
            RpAtomic* atomic = GetHierarchy(ped) ? GetFirstAtomic(ped->m_pRwClump) : nullptr;
            return atomic ? atomic->geometry : nullptr;
        }

        // Takes a vertex of the ped's mesh to the space of a bone
        const RwMatrix* GetSkinToBone(CPed* ped, int tag) {
            RpGeometry* geometry = GetGeometry(ped);
            RpSkin* skin = geometry ? RpSkinGeometryGetSkin(geometry) : nullptr;
            const RwMatrix* matrices = skin ? RpSkinGetSkinToBoneMatrices(skin) : nullptr;
            const int index = matrices ? RpHAnimIDGetIndex(GetHierarchy(ped), tag) : -1;
            return index >= 0 && index < static_cast<int>(RpSkinGetNumBones(skin)) ? &matrices[index] : nullptr;
        }

        // Position of a bone in the space of another one, before animation
        std::optional<CVector> GetBindPosition(CPed* ped, int tag, int inTag) {
            const RwMatrix* toBone = GetSkinToBone(ped, tag);
            const RwMatrix* toOther = GetSkinToBone(ped, inTag);
            if (!toBone || !toOther) {
                return std::nullopt;
            }
            // (not RwMatrixInvert: these matrices come from the model file with undefined flags)
            const CVector position = InverseRotate(*toBone, -CVector(toBone->pos));
            return Rotate(*toOther, position) + CVector(toOther->pos);
        }

        // Frontmost point of a triangle at the given height and side, in spine1 space
        bool ProjectOntoTriangle(const CVector& a, const CVector& b, const CVector& c, float height, float side, float& depth) {
            const float area = (b.x - a.x) * (c.z - a.z) - (c.x - a.x) * (b.z - a.z);
            if (std::abs(area) < 1e-9f) {
                return false;
            }
            const float u = ((height - a.x) * (c.z - a.z) - (c.x - a.x) * (side - a.z)) / area;
            const float v = ((b.x - a.x) * (side - a.z) - (height - a.x) * (b.z - a.z)) / area;
            if (u < 0.0f || v < 0.0f || u + v > 1.0f) {
                return false;
            }
            depth = a.y + u * (b.y - a.y) + v * (c.y - a.y);
            return true;
        }

        // The part of a ped's mesh that belongs to some bones, in the space of one of them
        class BodyPart
        {
        public:
            bool Load(CPed* ped, int boneTag, std::initializer_list<int> tags) {
                const RwMatrix* toBone = GetSkinToBone(ped, boneTag);
                m_pGeometry = GetGeometry(ped);
                if (!toBone || !m_pGeometry->triangles || !m_pGeometry->morphTarget || !m_pGeometry->morphTarget->verts) {
                    return false;
                }

                RpSkin* skin = RpSkinGeometryGetSkin(m_pGeometry);
                const auto* weights = RpSkinGetVertexBoneWeights(skin);
                const auto* boneIndices = RpSkinGetVertexBoneIndices(skin);
                if (!weights || !boneIndices) {
                    return false;
                }

                std::array<bool, 256> isPartBone{};
                for (const int tag : tags) {
                    const int index = RpHAnimIDGetIndex(GetHierarchy(ped), tag);
                    if (index >= 0 && index < static_cast<int>(isPartBone.size())) {
                        isPartBone[index] = true;
                    }
                }

                m_vertices.resize(m_pGeometry->numVertices);
                m_isPart.resize(m_pGeometry->numVertices);
                for (int i = 0; i < m_pGeometry->numVertices; ++i) {
                    const float w[4] = { weights[i].w0, weights[i].w1, weights[i].w2, weights[i].w3 };
                    float partWeight = 0.0f;
                    for (int k = 0; k < 4; ++k) {
                        if (isPartBone[(boneIndices[i] >> (8 * k)) & 0xFF]) {
                            partWeight += w[k];
                        }
                    }
                    m_isPart[i] = partWeight > 0.5f;
                    m_vertices[i] = Rotate(*toBone, m_pGeometry->morphTarget->verts[i]) + CVector(toBone->pos);
                }
                return true;
            }

            // Distance from the bone to the front of the mesh, around a height and side
            std::optional<float> GetFrontDepth(float height, float side) const {
                std::vector<float> depths;
                for (int row = -1; row <= 1; ++row) {
                    for (int column = -1; column <= 1; ++column) {
                        float front = MIN_SURFACE_DEPTH;
                        for (int t = 0; t < m_pGeometry->numTriangles; ++t) {
                            const RwUInt16* v = m_pGeometry->triangles[t].vertIndex;
                            float depth;
                            if (m_isPart[v[0]] && m_isPart[v[1]] && m_isPart[v[2]]
                                && ProjectOntoTriangle(m_vertices[v[0]], m_vertices[v[1]], m_vertices[v[2]],
                                    height + row * SURFACE_SAMPLE_STEP, side + column * SURFACE_SAMPLE_STEP, depth)) {
                                front = std::max(front, depth);
                            }
                        }
                        if (front > MIN_SURFACE_DEPTH) {
                            depths.push_back(front);
                        }
                    }
                }
                if (depths.empty()) {
                    return std::nullopt;
                }

                // The median ignores a single collar, chain or gap in the mesh
                std::nth_element(depths.begin(), depths.begin() + depths.size() / 2, depths.end());
                return depths[depths.size() / 2];
            }

        private:
            RpGeometry* m_pGeometry = nullptr;
            std::vector<CVector> m_vertices;
            std::vector<bool> m_isPart;
        };

        // Turn a bone so that direction from becomes direction to
        void TurnBone(RwMatrix& bone, const CVector& from, const CVector& to) {
            const CVector a = from.Normalized();
            const CVector b = to.Normalized();
            const CVector axis = CVector::Cross(a, b);
            const float cosine = CVector::Dot(a, b);
            if (cosine < -0.999f) {
                return;
            }

            const auto turn = [&](RwV3d& v) {
                const CVector in(v);
                v = in * cosine + CVector::Cross(axis, in) + axis * (CVector::Dot(axis, in) / (1.0f + cosine));
            };
            turn(bone.right);
            turn(bone.up);
            turn(bone.at);
        }

        // Keyframes hold a bone's rotation relative to its parent
        void StoreRotation(RpHAnimBlendInterpFrame* frame, const RwMatrix& bone, const RwMatrix& parent) {
            RwMatrix local = bone;
            local.right = InverseRotate(parent, bone.right);
            local.up = InverseRotate(parent, bone.up);
            local.at = InverseRotate(parent, bone.at);
            RtQuatConvertFromMatrix(&frame->orientation, &local);
        }

        // Two bone IK: move the hand by delta. It keeps its animated rotation, and the
        // elbow keeps pointing the way the animation has it.
        void MoveHand(CPed* ped, RpHAnimHierarchy* hier, const ArmTags& tags, const CVector& delta) {
            const int upperIndex = RpHAnimIDGetIndex(hier, tags.upper);
            const int foreIndex = RpHAnimIDGetIndex(hier, tags.fore);
            const int handIndex = RpHAnimIDGetIndex(hier, tags.hand);
            const RwMatrix* clavicle = GetBone(hier, tags.upper - 1);
            if (upperIndex < 0 || foreIndex < 0 || handIndex < 0 || !clavicle) {
                return;
            }

            const RwMatrix* bones = RpHAnimHierarchyGetMatrixArray(hier);
            RwMatrix upper = bones[upperIndex];
            RwMatrix fore = bones[foreIndex];
            const RwMatrix& hand = bones[handIndex];

            const CVector shoulder(upper.pos);
            const CVector elbow(fore.pos);
            const CVector wrist(hand.pos);
            const float upperLength = (elbow - shoulder).Magnitude();
            const float foreLength = (wrist - elbow).Magnitude();

            const CVector toTarget = wrist + delta - shoulder;
            const float targetDistance = toTarget.Magnitude();
            if (upperLength < 0.01f || foreLength < 0.01f || targetDistance < 0.01f) {
                return;
            }

            const CVector direction = toTarget / targetDistance;
            const float reach = std::clamp(targetDistance,
                std::abs(upperLength - foreLength) + 0.01f,
                (upperLength + foreLength) * MAX_ARM_STRETCH);

            // Elbow: on the circle around the shoulder-target line, on its animated side
            CVector side = elbow - shoulder;
            side -= direction * CVector::Dot(side, direction);
            if (side.Magnitude() < 0.001f) {
                return;
            }
            const float along = (upperLength * upperLength - foreLength * foreLength + reach * reach) / (2.0f * reach);
            const float out = std::sqrt(std::max(upperLength * upperLength - along * along, 0.0f));
            const CVector newElbow = shoulder + direction * along + side.Normalized() * out;
            const CVector newWrist = shoulder + direction * reach;

            TurnBone(upper, elbow - shoulder, newElbow - shoulder);
            TurnBone(fore, wrist - elbow, newWrist - newElbow);

            auto* frames = RpClumpGetAnimBlendClumpData(ped->m_pRwClump)->m_pFrames;
            const auto frame = [&](int index) {
                return reinterpret_cast<RpHAnimBlendInterpFrame*>(frames[index].m_pIFrame);
            };
            StoreRotation(frame(upperIndex), upper, *clavicle);
            StoreRotation(frame(foreIndex), fore, upper);
            StoreRotation(frame(handIndex), hand, fore);
        }

        // What each hand should touch right now, null when it just follows the animation
        Contacts FindContacts(CPed* ped, std::span<const Contact> table) {
            Contacts contacts{};
            const CAnimBlendAssociation* playing = nullptr;
            for (const Contact& contact : table) {
                const auto* anim = GrabAnimations::FindAssociation(ped, contact.animation);
                if (!anim || anim->m_fBlendDelta < 0.0f || (playing && anim != playing)) {
                    continue;
                }

                playing = anim;
                if (contact.target == eTarget::NONE || anim->m_fCurrentTime < contact.start || anim->m_fCurrentTime > contact.end) {
                    continue;
                }
                for (int hand = 0; hand < NUM_HANDS; ++hand) {
                    if (contact.hands & (1 << hand)) {
                        contacts[hand] = &contact;
                    }
                }
            }
            return contacts;
        }

        // Returns whether any hand is away from its animated position
        bool EaseHands(Hands& hands, const Contacts& contacts) {
            const float seconds = CTimer::ms_fTimeStep / 50.0f;
            bool isActive = false;
            for (int i = 0; i < NUM_HANDS; ++i) {
                const float step = contacts[i] ? seconds / contacts[i]->easeIn : -seconds / EASE_OUT_TIME;
                hands[i].ease = std::clamp(hands[i].ease + step, 0.0f, 1.0f);
                isActive |= hands[i].ease > 0.0f;
            }
            return isActive;
        }

        // How far a hand is from what it should touch. Needs up to date bone matrices.
        std::optional<CVector> GetDistanceToTarget(CPed* ped, CPed* partner, int hand, eTarget target) {
            RpHAnimHierarchy* hier = GetHierarchy(ped);
            RpHAnimHierarchy* partnerHier = GetHierarchy(partner);
            const RwMatrix* wrist = hier ? GetBone(hier, ARM_TAGS[hand].hand) : nullptr;
            const RwMatrix* fingers = hier ? GetBone(hier, ARM_TAGS[hand].fingers) : nullptr;
            if (!partnerHier || !wrist || !fingers) {
                return std::nullopt;
            }

            if (target == eTarget::WRIST) {
                // The peds face each other: the victim's right hand is next to the grabber's left
                const ArmTags& arm = ARM_TAGS[NUM_HANDS - 1 - hand];
                const RwMatrix* partnerElbow = GetBone(partnerHier, arm.fore);
                const RwMatrix* partnerWrist = GetBone(partnerHier, arm.hand);
                if (!partnerElbow || !partnerWrist) {
                    return std::nullopt;
                }

                // Close the hand on the side of the arm where the animation has it
                const CVector palm = (CVector(wrist->pos) + CVector(fingers->pos)) * 0.5f;
                const CVector forearm = CVector(partnerWrist->pos) - CVector(partnerElbow->pos);
                const CVector direction = forearm.Normalized();
                const CVector grip = CVector(partnerElbow->pos) + forearm * WRIST_POSITION;
                CVector side = palm - grip;
                side -= direction * CVector::Dot(side, direction);
                if (side.Magnitude() < 0.001f) {
                    return std::nullopt;
                }
                return grip + side.Normalized() * WRIST_GRIP_RADIUS - palm;
            }

            const bool isFace = target == eTarget::FACE;
            const RwMatrix* bone = GetBone(partnerHier, isFace ? HEAD_TAG : SPINE_TAG);
            if (!bone) {
                return std::nullopt;
            }
            return Rotate(*bone, isFace ? s_shape.face : s_shape.chest[hand]) + CVector(bone->pos) - CVector(fingers->pos);
        }

        void MoveHands(CPed* ped, CPed* partner, Hands& hands, const Contacts& contacts) {
            RpHAnimHierarchy* hier = GetHierarchy(ped);
            const auto* clumpData = hier ? RpClumpGetAnimBlendClumpData(ped->m_pRwClump) : nullptr;
            if (!clumpData || !clumpData->m_pFrames || (clumpData->m_pFrames[0].m_nFlags & FRAME_KEYS_OUTDATED)) {
                return;
            }

            // Both peds have moved since their bone matrices were last calculated
            ped->UpdateRpHAnim();
            if (GetHierarchy(partner) && (contacts[HAND_RIGHT] || contacts[HAND_LEFT])) {
                partner->UpdateRpHAnim();
            }

            const float sinH = std::sin(ped->m_fHeadingCurrent);
            const float cosH = std::cos(ped->m_fHeadingCurrent);
            for (int i = 0; i < NUM_HANDS; ++i) {
                HandState& hand = hands[i];
                if (hand.ease <= 0.0f) {
                    continue;
                }

                if (contacts[i]) {
                    if (const auto distance = GetDistanceToTarget(ped, partner, i, contacts[i]->target)) {
                        hand.offset = CVector(
                            distance->x * cosH + distance->y * sinH,
                            distance->y * cosH - distance->x * sinH,
                            distance->z);
                    }
                }

                const CVector delta(
                    hand.offset.x * cosH - hand.offset.y * sinH,
                    hand.offset.x * sinH + hand.offset.y * cosH,
                    hand.offset.z);
                MoveHand(ped, hier, ARM_TAGS[i], delta * SmoothStep(hand.ease));
            }

            ped->UpdateRpHAnim();
        }

        void SetVictim(CPed* victim) {
            if (s_victim == victim) {
                return;
            }

            auto** reference = reinterpret_cast<CEntity**>(&s_victim);
            if (s_victim) {
                s_victim->CleanUpOldReference(reference);
            }
            s_victim = victim;
            if (s_victim) {
                s_victim->RegisterReference(reference);
            }
            s_victimHands = {};
        }
    }

    VictimShape MeasureVictim(CPed* victim)
    {
        VictimShape shape;

        BodyPart torso;
        const auto neck = GetBindPosition(victim, NECK_TAG, SPINE_TAG);
        if (!neck || neck->x < 0.05f || !torso.Load(victim, SPINE_TAG, { 2, 3, 4, 21, 31, 201, 301, 302 })) {
            return shape;
        }

        const float height = neck->x * GRIP_HEIGHT;
        for (int hand = 0; hand < NUM_HANDS; ++hand) {
            // The peds face each other: the grabber's right hand is on the victim's left
            const float side = hand == HAND_RIGHT ? GRIP_SIDE : -GRIP_SIDE;
            const auto depth = torso.GetFrontDepth(height, side);
            if (!depth) {
                return shape;
            }
            shape.chest[hand] = CVector(height, *depth - GRIP_SINK, side);
            shape.chestDepth += *depth / static_cast<float>(NUM_HANDS);
        }

        BodyPart head;
        std::optional<float> faceDepth;
        if (head.Load(victim, HEAD_TAG, { HEAD_TAG, 6, 7, 8 })) {
            faceDepth = head.GetFrontDepth(FACE_HEIGHT, 0.0f);
        }
        shape.face = CVector(FACE_HEIGHT, faceDepth.value_or(DEFAULT_FACE_DEPTH), 0.0f);

        shape.valid = true;
        return shape;
    }

    float GetHoldDistance(const VictimShape& shape)
    {
        if (!shape.valid) {
            return GrabAnimations::FINAL_OFFSET_FORWARD;
        }
        return std::clamp(ANIM_HANDS_FORWARD + shape.chestDepth, MIN_HOLD_DISTANCE, MAX_HOLD_DISTANCE);
    }

    void Update(CPed* grabber, const CGrabContext* context)
    {
        const bool isGrabbing = context && context->IsValid();
        if (isGrabbing) {
            SetVictim(context->GetVictim());
            s_shape = context->GetVictimShape();
        }

        const bool canTouch = s_victim && s_shape.valid;
        const Contacts grabberContacts = canTouch ? FindContacts(grabber, GRABBER_CONTACTS) : Contacts{};
        const Contacts victimContacts = canTouch && isGrabbing ? FindContacts(s_victim, VICTIM_CONTACTS) : Contacts{};

        const bool moveGrabber = EaseHands(s_grabberHands, grabberContacts);
        const bool moveVictim = EaseHands(s_victimHands, victimContacts);

        // The grabber first, the victim holds on to their arms
        if (moveGrabber) {
            MoveHands(grabber, s_victim, s_grabberHands, grabberContacts);
        }
        if (moveVictim) {
            MoveHands(s_victim, grabber, s_victimHands, victimContacts);
        }

        // The release animation pushes the victim after the grab has ended
        if (!isGrabbing && !moveGrabber && !moveVictim
            && !GrabAnimations::FindAssociation(grabber, GrabAnimations::ANIM_GRAB_RELEASE)) {
            SetVictim(nullptr);
        }
    }

    void Reset()
    {
        SetVictim(nullptr);
        s_grabberHands = {};
        s_victimHands = {};
    }
}
