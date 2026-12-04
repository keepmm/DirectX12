#pragma once

#include <algorithm>
#include <vector>
#include "ModelData.hpp"
#include <functional>
#include <algorithm>
#include <DirectXMath.h>
#include "MmdPhysics.hpp"
#include "KawaiiPhysics.hpp"

#define NOMINMAX
#undef min
#undef max

inline void RebuildMorphOffsets(
	const MorphSet& morphSet,const std::vector<float>& weights,
	size_t vertexCount, std::vector<float3>& out
)
{
	// クリア
	out.assign(vertexCount, float3{ 0.0f,0.0f,0.0f });

	std::function<void(int, float)> apply = [&](int idx, float w)
		{
			// 0.0f 近似値は無視
			if (idx < 0 || idx >= (int)morphSet.morphs.size() || fabsf(w) < 1e-6f) return;
			const MorphData& m = morphSet.morphs[idx];
			if (m.type == 1)
			{
				for (const auto& vo : m.vertexOffsets)
				{
					// 頂点インデックスが範囲外なら無視
					if (vo.vertexIndex >= vertexCount) continue;
					out[vo.vertexIndex].x += vo.offset.x * w;
					out[vo.vertexIndex].y += vo.offset.y * w;
					out[vo.vertexIndex].z += vo.offset.z * w;
				}
			}
			// グループの場合は再帰的に適用
			else if (m.type == 0)
			{
				for(const auto& [refIdx,rate] : m.groupOffsets)
				{
					apply(refIdx, w * rate);
				}
			}
		};

	for (size_t i = 0; i < weights.size(); ++i)
	{
		if (fabsf(weights[i]) > 1e-6f) apply((int)i, weights[i]);
	}
}

/// @brief クリップの表情モーフを time秒 でサンプルして weights に書き込む
/// @param missing 解決できなかったモーフ名の受け取り先(デバッグ用、省略可)
/// @return 前回から重みが変化したら true(= オフセットの再ビルドが必要)
inline bool SampleMorphWeights(
	const AnimationClip& clip, float time,
	const MorphSet& morphSet, std::vector<float>& weights,
	std::vector<std::string>* missing = nullptr)
{
	if (clip.morphChannels.empty()) return false;

	std::vector<float> next(morphSet.morphs.size(), 0.0f);

	for (const auto& ch : clip.morphChannels)
	{
		if (ch.keyFrames.empty()) continue;

		auto it = morphSet.nameToIndex.find(ch.morphName);
		if (it == morphSet.nameToIndex.end())
		{
			// モデルに無い表情はスキップ(VMDは他モデル用の名前も含むため正常)
			if (missing) missing->push_back(ch.morphName);
			continue;
		}

		const auto& keys = ch.keyFrames;
		float w;
		if (time <= keys.front().time)     w = keys.front().weight;
		else if (time >= keys.back().time) w = keys.back().weight;
		else
		{
			// time以降の最初のキーを二分探索し、直前のキーとの間を線形補間
			auto hi = std::lower_bound(keys.begin(), keys.end(), time,
				[](const MorphKeyFrame& k, float t) { return k.time < t; });
			const MorphKeyFrame& b = *hi;
			const MorphKeyFrame& a = *(hi - 1);
			const float span = b.time - a.time;
			const float t = (span > 1e-6f) ? (time - a.time) / span : 0.0f;
			w = a.weight + (b.weight - a.weight) * t;   // VMDの表情補間は線形
		}

		const int idx = it->second;
		if (idx >= 0 && idx < (int)next.size()) next[idx] = w;
	}

	// 重みが動いたフレームだけ再ビルドさせる(RebuildMorphOffsetsは全頂点走査で重い)
	if (weights.size() != next.size()) { weights = std::move(next); return true; }
	for (size_t i = 0; i < next.size(); ++i)
	{
		if (fabsf(weights[i] - next[i]) > 1e-4f) { weights = std::move(next); return true; }
	}
	return false;
}

// クリップを time秒 でサンプルし、スキン行列パレット(転置済み)を outPalette に生成
inline void ComputePalette(
	const Skeleton& skel, const SkinData& skin,
	const AnimationClip& clip, float time,
	std::vector<float4x4>& outPalette,
	MmdPhysics* physics = nullptr,float dt = 0.0f,
	KawaiiPhysics* kawaii = nullptr,
	const KawaiiPhysicsSettings* kawaiiSettings = nullptr,
	const float4x4* entityWorld = nullptr,
	const AnimationClip* blendFrom = nullptr, float blendFromTime = 0.0f, float blendWeight = 1.0f,
	std::vector<float4x4>* outNodeGlobals = nullptr)
{
	using namespace DirectX;

	// 再生位置。ループはクリップを進める側(AnimatorSystem)で巻き戻しているので、ここでは範囲に収めるだけ。
	// fmodf にすると、ループしないクリップが終わった瞬間(time == duration)に先頭の姿勢へ戻ってしまう
	auto clampTime = [](const AnimationClip& c, float t)
		{
			if (c.duration <= 1e-6f) return 0.0f;
			if (t >= c.duration) return c.duration;
			return t < 0.0f ? fmodf(t, c.duration) + c.duration : t;
		};
	const float sampleTime = clampTime(clip, time);
	const float blendSampleTime = blendFrom ? clampTime(*blendFrom, blendFromTime) : 0.0f;
	// 切り替え元の重みが残っている間だけ、2つのクリップを混ぜる
	const bool blending = blendFrom != nullptr && blendWeight < 1.0f;

	// キーフレーム補間
	// キーは時刻昇順なので二分探索する(先頭からの線形走査だと
	// 長いVMDでボーン数×キー数になり、ここだけで数十msかかる)
	auto sample = [&](const BoneAnimationChannel& ch, float t) -> KeyFrame
		{
			const auto& ks = ch.keyFrames;
			if (ks.size() == 1) return ks[0];

			if (t >= ks.back().time) return ks.back();

			const auto it = std::upper_bound(ks.begin(), ks.end(), t,
				[](float v, const KeyFrame& k) { return v < k.time; });
			if (it == ks.begin()) return ks.front();

			const KeyFrame& a = *(it - 1);
			const KeyFrame& b = *it;
			float f = (t - a.time) / std::max(b.time - a.time, 1e-6f);
			KeyFrame r;
			XMStoreFloat3(&r.position, XMVectorLerp(XMLoadFloat3(&a.position), XMLoadFloat3(&b.position), f));
			XMStoreFloat4(&r.rotation, XMQuaternionSlerp(XMLoadFloat4(&a.rotation), XMLoadFloat4(&b.rotation), f));
			XMStoreFloat3(&r.scale, XMVectorLerp(XMLoadFloat3(&a.scale), XMLoadFloat3(&b.scale), f));
			return r;
		};

	const size_t nodeCount = skel.nodes.size();

	// 毎フレーム確保し直すとボーン数ぶんの malloc/free がフレームごとに走るので使い回す
	// (thread_local なので ThreadPool から呼ばれても衝突しない)
	thread_local std::vector<XMMATRIX> local, global;
	thread_local std::vector<XMVECTOR> boneRot, boneTrans, boneScale;
	thread_local std::vector<const BoneAnimationChannel*> nodeChannel, blendChannel;

	local.assign(nodeCount, XMMATRIX{});
	global.assign(nodeCount, XMMATRIX{});
	boneRot.assign(nodeCount, XMVECTOR{});
	boneTrans.assign(nodeCount, XMVECTOR{});
	boneScale.assign(nodeCount, XMVECTOR{});
	nodeChannel.assign(nodeCount, nullptr);
	blendChannel.assign(nodeCount, nullptr);
	for (const auto& ch : clip.channels)
	{
		auto it = skel.nameToIndex.find(ch.boneName);
		if (it != skel.nameToIndex.end()) nodeChannel[it->second] = &ch;
	}
	if (blending)
	{
		for (const auto& ch : blendFrom->channels)
		{
			auto it = skel.nameToIndex.find(ch.boneName);
			if (it != skel.nameToIndex.end()) blendChannel[it->second] = &ch;
		}
	}

	// 1つのノードの姿勢(回転・移動・拡大縮小)。キーが無いノードはバインド姿勢のまま。
	// FBX はノードに軸の補正回転(Z 上 → Y 上)と単位の拡大縮小(Blender の 100 倍など)が入っている。
	// 拡大縮小を捨てると、オフセット行列(拡大縮小込みで作られている)と食い違い、
	// アーマチュアに 100 倍が入っているモデルは頂点が明後日の方向へ飛ぶ。
	// PMX のローカルは平行移動だけなので、回転と拡大縮小を取り出しても結果は変わらない
	auto nodePose = [&](size_t i, const BoneAnimationChannel* ch, float t,
		XMVECTOR& rot, XMVECTOR& trans, XMVECTOR& scale)
		{
			if (ch && !ch->keyFrames.empty())
			{
				const KeyFrame kf = sample(*ch, t);
				rot = XMQuaternionNormalize(XMLoadFloat4(&kf.rotation));
				trans = XMVectorSet(kf.position.x, kf.position.y, kf.position.z, 0.0f);
				scale = XMLoadFloat3(&kf.scale);
				return;
			}
			const XMMATRIX m = XMLoadFloat4x4(&skel.nodes[i].localTransform);
			XMVECTOR s, q, tr;
			if (XMMatrixDecompose(&s, &q, &tr, m)) { rot = q; scale = s; }
			else { rot = XMQuaternionIdentity(); scale = XMVectorSplatOne(); }
			trans = m.r[3];	// 平行移動成分
		};

	// FK ローカル回転 / 移動 / 拡大縮小を計算
	for (size_t i = 0; i < nodeCount; ++i)
	{
		nodePose(i, nodeChannel[i], sampleTime, boneRot[i], boneTrans[i], boneScale[i]);
		if (blending)
		{
			// 切り替え元の姿勢から今のクリップへ寄せていく(クロスフェード)。
			// 行列ではなく回転・移動・拡大縮小ごとに混ぜないと、途中で体が縮んだり歪んだりする
			XMVECTOR r0, t0, s0;
			nodePose(i, blendChannel[i], blendSampleTime, r0, t0, s0);
			boneRot[i] = XMQuaternionNormalize(XMQuaternionSlerp(r0, boneRot[i], blendWeight));
			boneTrans[i] = XMVectorLerp(t0, boneTrans[i], blendWeight);
			boneScale[i] = XMVectorLerp(s0, boneScale[i], blendWeight);
		}
	}

	// FK ローカル行列を計算(拡大縮小 → 回転 → 移動の順。DirectXMath は行ベクトルなので左から掛ける)
	auto buildlocal = [&](size_t i)
		{
			local[i] = XMMatrixScalingFromVector(boneScale[i]);
			local[i] = XMMatrixMultiply(local[i], XMMatrixRotationQuaternion(boneRot[i]));
			local[i] = XMMatrixMultiply(local[i], XMMatrixTranslationFromVector(boneTrans[i]));
		};
	for (size_t i = 0; i < nodeCount; ++i)
	{
		buildlocal(i);
	}

	auto ComputeGlobal = [&]()
		{
			for (size_t i = 0; i < nodeCount; ++i)
			{
				int p = skel.nodes[i].parentIndex;
				global[i] = (p >= 0) ? local[i] * global[p] : local[i];
			}
		};
	ComputeGlobal();

	// CCD IK & ボーンの継承（付与親）
	{
		static bool logged = false;
		if (!logged) {
			logged = true;
			LOG->LogInfo("IK count = " + std::to_string(skel.iks.size()));
			for (auto& ik : skel.iks)
			{
				std::string tn = (ik.targetIndex >= 0 && ik.targetIndex < (int)skel.nodes.size())
					? skel.nodes[ik.targetIndex].name : "?";
				std::string bn = (ik.boneIndex >= 0 && ik.boneIndex < (int)skel.nodes.size())
					? skel.nodes[ik.boneIndex].name : "?";
				LOG->LogInfo("  IK bone=" + bn + " target=" + tn
					+ " links=" + std::to_string(ik.links.size()));
			}
		}
	}

	// IK リンクとして回転させられるボーン（左足・右足など）と、それに依存する付与ボーンを印付けする。
	// ・腰キャンセル等の付与（付与親が IK リンクでない）は足 IK より前に適用する必要がある。
	// ・足D（付与親 = 足）等の付与は足 IK の結果をコピーするため、足 IK の後に適用する必要がある。
	// ・足補助IK（短パンの裾追従など、足D の子にある補助 IK）は足D の付与が終わった後に解く必要がある。
	thread_local std::vector<uint8_t> isIkLink, isPostIkAppend;
	isIkLink.assign(nodeCount, 0);
	for (const auto& ik : skel.iks)
	{
		for (const auto& lk : ik.links)
		{
			if (lk.boneIndex >= 0 && lk.boneIndex < (int)nodeCount)
				isIkLink[lk.boneIndex] = 1;
		}
	}
	isPostIkAppend.assign(nodeCount, 0);
	for (size_t i = 0; i < nodeCount; ++i)
	{
		const int sp = skel.nodes[i].appendParentIndex;
		if (sp >= 0 && sp < (int)nodeCount && (isIkLink[sp] || isPostIkAppend[sp]))
			isPostIkAppend[i] = 1;
	}

	// postIk == false : 付与親が IK リンクに依存しないボーン（腰キャンセルなど）
	// postIk == true  : 付与親が IK リンクに依存するボーン（左足D・右足Dなど）
	auto applyAppendFiltered = [&](bool postIk)
		{
			bool anyChanged = false;
			for (size_t i = 0; i < nodeCount; ++i)
			{
				const BoneNode& node = skel.nodes[i];
				const int sp = node.appendParentIndex;
				if (sp < 0 || sp >= (int)nodeCount) continue;

				const bool depOnIk = (isIkLink[sp] != 0) || (isPostIkAppend[sp] != 0);
				if (depOnIk != postIk) continue;

				bool changed = false;

				// 回転継承
				if (node.appendRotation)
				{
					XMVECTOR add = XMQuaternionSlerp(XMQuaternionIdentity(), boneRot[sp], node.appendRate);
					boneRot[i] = XMQuaternionNormalize(XMQuaternionMultiply(add, boneRot[i]));
					changed = true;
				}

				// 移動継承
				if (node.appendMove)
				{
					XMVECTOR bindSp = XMLoadFloat4x4(&skel.nodes[sp].localTransform).r[3];
					XMVECTOR deltaT = XMVectorSubtract(boneTrans[sp], bindSp);
					boneTrans[i] = XMVectorAdd(boneTrans[i], XMVectorScale(deltaT, node.appendRate));
					changed = true;
				}

				if (changed)
				{
					buildlocal(i);
					anyChanged = true;
				}
			}
			if (anyChanged) ComputeGlobal();
		};

	// IK ボーン（目標点）の親階層に「IK 後に付与されるボーン（右足Dなど）」が含まれるか判定
	auto dependsOnPostIkAppend = [&](const IkData& ik) -> bool
		{
			int cur = ik.boneIndex;
			while (cur >= 0 && cur < (int)nodeCount)
			{
				if (isPostIkAppend[cur]) return true;
				cur = skel.nodes[cur].parentIndex;
			}
			return false;
		};

	// 1本の IK チェーンを解く
	auto solveIk = [&](const IkData& ik)
		{
			if (ik.boneIndex < 0 || ik.targetIndex < 0) return;

			// FKベイクモーション対策：
			// IKボーンにキーフレームが無く、かつリンクボーン側に直接アニメが入っている場合だけスキップする。
			// （左足補助IK・服上IK などのモデル内部の補助IKは VMD にチャンネル自体が存在しないため、
			//   無条件に弾くとズボンや服の裾が脚に追従しなくなる）
			const BoneAnimationChannel* ikCh = nodeChannel[ik.boneIndex];
			if (!ikCh || ikCh->keyFrames.size() <= 1)
			{
				bool linkAnimated = false;
				for (const auto& lk : ik.links)
				{
					if (lk.boneIndex >= 0 && lk.boneIndex < (int)nodeCount &&
						nodeChannel[lk.boneIndex] && nodeChannel[lk.boneIndex]->keyFrames.size() > 1)
					{
						linkAnimated = true;
						break;
					}
				}
				if (linkAnimated) return;
			}

			// このIKで再計算が必要なボーン列を構築する
			thread_local std::vector<int> ikChains, linkBones;
			ikChains.clear();
			linkBones.clear();

			for (const auto& lk : ik.links)
			{
				if (lk.boneIndex >= 0)
					linkBones.push_back(lk.boneIndex);
			}
			{
				int remaining = (int)linkBones.size();
				int cur = ik.targetIndex;
				while (cur >= 0)
				{
					ikChains.push_back(cur);
					for (int lb : linkBones)
						if (lb == cur)
						{
							--remaining; break;
						}
					if (remaining <= 0) break;
					cur = skel.nodes[cur].parentIndex;
				}
				std::reverse(ikChains.begin(), ikChains.end());	// 親 -> 子順
			}

			auto ComputeChain = [&]()
				{
					for (int c : ikChains)
					{
						int p = skel.nodes[c].parentIndex;
						global[c] = (p >= 0) ? local[c] * global[p] : local[c];
					}
				};

			// IKの反復回数だけループ
			for (int loop = 0; loop < ik.loopCount; ++loop)
			{
				for (const auto& link : ik.links)
				{
					const int li = link.boneIndex;
					if (li < 0) continue;

					const XMVECTOR targetPos = global[ik.boneIndex].r[3];
					const XMVECTOR effPos = global[ik.targetIndex].r[3];
					if (XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(effPos, targetPos))) < 1e-6f) break;

					const XMMATRIX invG = XMMatrixInverse(nullptr, global[li]);
					XMVECTOR effPosLocal = XMVector3TransformCoord(effPos, invG);
					XMVECTOR targetPosLocal = XMVector3TransformCoord(targetPos, invG);
					XMVECTOR linkPosLocal = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);

					XMVECTOR le = XMVector3Normalize(XMVectorSubtract(effPosLocal, linkPosLocal));
					XMVECTOR lt = XMVector3Normalize(XMVectorSubtract(targetPosLocal, linkPosLocal));

					float dot = std::clamp(XMVectorGetX(XMVector3Dot(le, lt)), -1.0f, 1.0f);
					float angle = acosf(dot);
					if (angle < 1e-6f) continue;
					angle = std::min(angle, ik.limitAngle);

					XMVECTOR axis = XMVector3Cross(le, lt);
					if (XMVectorGetX(XMVector3LengthSq(axis)) < 1e-8f) continue;
					axis = XMVector3Normalize(axis);

					XMVECTOR rot = XMQuaternionRotationAxis(axis, angle);
					boneRot[li] = XMQuaternionNormalize(XMQuaternionMultiply(boneRot[li], rot));

					// ひざ等の角度制限
					if (link.hasLimit)
					{
						XMFLOAT4 q;
						XMStoreFloat4(&q, boneRot[li]);

						if (link.lowerLimit.y > -1e-5f && link.upperLimit.y < 1e-5f &&
							link.lowerLimit.z > -1e-5f && link.upperLimit.z < 1e-5f)
						{
							// 現在のボーンのローカル回転からX軸回転量だけを抽出
							float pitch = 2.0f * atan2f(q.x, q.w);
							pitch = std::clamp(pitch, link.lowerLimit.x, link.upperLimit.x);

							// X軸のみのクォータニオンとして再構成
							boneRot[li] = XMQuaternionRotationAxis(XMVectorSet(1, 0, 0, 0), pitch);
						}
						else
						{
							float pitch = asinf(std::clamp(2.0f * (q.w * q.x - q.y * q.z), -1.0f, 1.0f));
							float yaw = atan2f(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.x * q.x + q.y * q.y));
							float roll = atan2f(2.0f * (q.w * q.z + q.x * q.y), 1.0f - 2.0f * (q.z * q.z + q.x * q.x));

							pitch = std::clamp(pitch, link.lowerLimit.x, link.upperLimit.x);
							yaw = std::clamp(yaw, link.lowerLimit.y, link.upperLimit.y);
							roll = std::clamp(roll, link.lowerLimit.z, link.upperLimit.z);

							boneRot[li] = XMQuaternionRotationRollPitchYaw(pitch, yaw, roll);
						}
					}

					buildlocal(li);	// ローカル行列を更新
					ComputeChain();	// グローバル行列を更新
				}
			}
		};

	// 1. IK前に解決できる付与親（腰キャンセルなど）を適用
	applyAppendFiltered(false);

	// 2. 通常のIK（足IK・服上IKなど）を解決
	for (const auto& ik : skel.iks)
	{
		if (!dependsOnPostIkAppend(ik))
			solveIk(ik);
	}
	ComputeGlobal();

	// 3. IK結果をコピーする付与親（足D・ひざD・足首Dなど）を適用
	applyAppendFiltered(true);

	// 4. 足D等の配下にある補助IK（左足補助IK・右足補助IKなど、短パン追従用）を解決
	bool anyPostIk = false;
	for (const auto& ik : skel.iks)
	{
		if (dependsOnPostIkAppend(ik))
		{
			solveIk(ik);
			anyPostIk = true;
		}
	}
	if (anyPostIk) ComputeGlobal();

	// ---- 物理適用 ---- //
	if (physics && physics->IsValid())
	{
		physics->StepFetch(global);
		physics->StepBegin(global, dt);
	}

	// ---- 揺れもの（Kawaii Physics） ---- //
	// FK / IK / 付与親をすべて適用したあとの global を直接書き換える。
	// MmdPhysics と同じ位置だが、こちらは剛体を持たずボーン列だけで完結する。
	if (kawaii && kawaiiSettings)
	{
		const XMMATRIX w = entityWorld ? XMLoadFloat4x4(entityWorld) : XMMatrixIdentity();
		kawaii->Apply(skel, global, w, *kawaiiSettings, dt);
	}

	// ノードごとのモデル空間の行列。スクリプトが手に武器を持たせるときなどに読む
	// (パレットはオフセット行列を掛けた後なので、ボーンの位置そのものは取り出せない)
	if (outNodeGlobals)
	{
		outNodeGlobals->resize(nodeCount);
		for (size_t i = 0; i < nodeCount; ++i) XMStoreFloat4x4(&(*outNodeGlobals)[i], global[i]);
	}

	// パレット
	outPalette.resize(skin.boneNames.size());
	for (size_t b = 0; b < skin.boneNames.size(); ++b)
	{
		XMMATRIX g = XMMatrixIdentity();
		auto it = skel.nameToIndex.find(skin.boneNames[b]);
		if(it != skel.nameToIndex.end())
		{
			int bi = it->second;
			g = global[bi];
		}
		XMMATRIX offset = XMLoadFloat4x4(&skin.offsetMatrices[b]);
		XMStoreFloat4x4(&outPalette[b], XMMatrixTranspose(offset * g));

		// 異常検出
		const float m30 = outPalette[b].m[3][0], m31 = outPalette[b].m[3][1], m32 = outPalette[b].m[3][2];
		if (!std::isfinite(m30) || fabsf(m30) > 1e4f || fabsf(m31) > 1e4f || fabsf(m32) > 1e4f)
		{
			static int logged = 0;
			if (logged++ < 20)
				LOG->LogError("bad palette bone[" + std::to_string(b) + "]='" + skin.boneNames[b]
					+ "' t=(" + std::to_string(m30) + "," + std::to_string(m31) + "," + std::to_string(m32) + ")");
		}
	}
}
