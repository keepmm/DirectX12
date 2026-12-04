/*****************************************************************//**
 * \file   EntityClone.cpp
 * \brief  シーンに置いた Entity を子ごと複製する
 *
 * 作成者 keepm
 * 作成日 2026/10/18
 * 更新履歴	10/18 作成
 * *********************************************************************/
#include "EntityClone.hpp"
#include "Components.hpp"
#include "ModelLoader.hpp"
#include "RuntimeScene.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace
{
	// スクリプトの更新中に ScriptComponent を足すと、走査中の unordered_map が
	// 組み替わって壊れることがあるので、付けるのはフレームの終わりまで待つ。
	// ScriptComponent そのものは unique_ptr を持っていてコピーできないので、名前と値だけ預かる
	struct S_PENDING_SCRIPT
	{
		Entity entity;
		std::vector<std::string> scriptNames;
		std::unordered_map<std::string, std::unordered_map<std::string, FieldValue>> values;
	};
	std::vector<S_PENDING_SCRIPT> g_PendingScripts;

	template<class T>
	void Copy(World& w, Entity src, Entity dst)
	{
		if (w.HasComponent<T>(src)) w.AddComponent<T>(dst, w.GetComponent<T>(src));
	}
}

Entity EntityClone::Clone(World& w, Entity src, Entity parent)
{
	if (!w.IsEntityAlive(src)) return INVALID_ENTITY;
	const Entity dst = w.CreateEntity();

	Copy<TransformComponent>(w, src, dst);
	if (parent != INVALID_ENTITY && w.HasComponent<TransformComponent>(dst))
	{
		w.GetComponent<TransformComponent>(dst).parent = parent;
	}
	Copy<NameComponent>(w, src, dst);
	Copy<TagComponent>(w, src, dst);
	Copy<MeshComponent>(w, src, dst);
	Copy<MaterialComponent>(w, src, dst);
	Copy<ColliderComponent>(w, src, dst);
	Copy<RigidBodyComponent>(w, src, dst);
	Copy<CharacterControllerComponent>(w, src, dst);
	Copy<LightComponent>(w, src, dst);
	Copy<ParticleEmitterComponent>(w, src, dst);
	Copy<SpinComponent>(w, src, dst);
	// AudioSource は再生中のボイスを指すポインタを持つので写さない

	// 物理の実体はお手本の物なので写さない。PhysicsWorld が次の同期で作り直す
	if (w.HasComponent<RigidBodyComponent>(dst)) w.GetComponent<RigidBodyComponent>(dst).actor = nullptr;
	if (w.HasComponent<ColliderComponent>(dst))  w.GetComponent<ColliderComponent>(dst).shape = nullptr;
	if (w.HasComponent<CharacterControllerComponent>(dst))
	{
		auto& cc = w.GetComponent<CharacterControllerComponent>(dst);
		cc.velocity = { 0.0f, 0.0f, 0.0f };
		cc.pendingMove = { 0.0f, 0.0f, 0.0f };
		cc.isGrounded = false;
	}

	// お手本がまだ読み込み中なら、複製の方も読む(使い回しが効くので二重には読まない)
	if (w.HasComponent<MeshComponent>(dst))
	{
		const auto& mc = w.GetComponent<MeshComponent>(dst);
		if (!mc.mesh && !mc.FilePath.empty())
		{
			ModelLoader::PopulateModelEntity(w, dst, mc.FilePath, RuntimeScene::Current(), -1, false, {}, false);
		}
	}

	// スクリプトは名前と値だけ写す。実体(behaviors)は cr_main が名前から作り直す
	if (w.HasComponent<ScriptComponent>(src))
	{
		const auto& s = w.GetComponent<ScriptComponent>(src);
		g_PendingScripts.push_back({ dst, s.scriptNames, s.values });
	}

	// 子も複製する。先に集めるのは、複製で Transform が増えて走査が壊れないように
	std::vector<Entity> children;
	w.Each<TransformComponent>([&](Entity e, TransformComponent& t)
		{
			if (t.parent == src) children.push_back(e);
		});
	for (Entity c : children) Clone(w, c, dst);

	return dst;
}

void EntityClone::FlushPending(World& w)
{
	for (auto& p : g_PendingScripts)
	{
		if (!w.IsEntityAlive(p.entity)) continue;
		ScriptComponent sc{};
		sc.scriptNames = std::move(p.scriptNames);
		sc.values = std::move(p.values);
		w.AddComponent<ScriptComponent>(p.entity, std::move(sc));
	}
	g_PendingScripts.clear();
}
