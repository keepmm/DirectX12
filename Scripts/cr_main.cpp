#include "cr.h"
#include "ScriptContext.hpp"
#include <windows.h>
#include "World.hpp"
#include "MonoBehavior.hpp"
#include "Components.hpp"
#include <DirectXMath.h>
#include "RegisterScript.hpp"
#include "Debug.hpp"
#include "GameAPI.hpp"

static void BuildOne(World* w, Entity e, ScriptComponent& sc, const std::string& name)
{
	auto b = RegisterScript::Get().Create(name);
	if (!b) return;
	b->Attach(w, e);

	// メタ情報を exe側にスナップショット
	auto& descs = sc.fieldDescs[name];
	descs.clear();
	for (auto& f : b->GetField())
		descs.push_back({ f.name, f.type, f.RangeMin, f.RangeMax });

	// 値：保存済みがあれば適用、無ければ現在値(デフォルト)を取り込む
	auto& vals = sc.values[name];
	if (!vals.empty()) b->ApplyValues(vals);
	else               b->CaptureValues(vals);

	sc.behaviors.push_back(std::move(b));
}

static void RebuildBehaviors(World& w)
{
	w.Each<ScriptComponent>([&w](Entity e, ScriptComponent& sc)
		{
			sc.behaviors.clear();
			for (auto& name : sc.scriptNames)
			{
				BuildOne(&w, e, sc, name);
			}
		});
}

CR_EXPORT int cr_main(cr_plugin* ctx, cr_op operation)
{
	auto* host = static_cast<ScriptContext*>(ctx->userdata);

	switch (operation)
	{	
	case CR_LOAD:
		if (host->savedScripts) *host->savedScripts = RegisterScript::Get().Names();
		if (host->world) RebuildBehaviors(*host->world);
		// LOG登録
		Debug::g_LogInfo	= host->logInfo;
		Debug::g_LogWarning = host->logWarning;
		Debug::g_LogError	= host->logError;
		GameAPI::g_LaunchFirework = host->launchFirework;
		GameAPI::g_Instantiate = host->instantiate;
		GameAPI::g_Destroy = host->destroyEntity;
		GameAPI::g_LoadScene = host->loadScene;
		GameAPI::g_Raycast = host->raycast;
		GameAPI::g_OverlapSphere = host->overlapSphere;
		GameAPI::g_AddForce = host->addForce;
		GameAPI::g_SetVelocity = host->setVelocity;
		GameAPI::g_GetVelocity = host->getVelocity;
		GameAPI::g_CloneEntity = host->cloneEntity;
		GameAPI::g_SetMesh = host->setMesh;
		GameAPI::g_SpawnGpuParticles = host->spawnGpuParticles;

		break;
	case CR_STEP:
		if (host->world)
			host->world->Each<ScriptComponent>([&](Entity e, ScriptComponent& sc)
				{
					if (sc.behaviors.size() != sc.scriptNames.size())
					{
						sc.behaviors.clear();
						for (auto& name : sc.scriptNames) BuildOne(host->world, e, sc, name);
					}
					// インスペクタの値を流し込むのは、編集中と、再生中にインスペクタで触ったときだけ。
					// 再生中に毎フレーム流すと、スクリプトが自分で変えた値が次のフレームで元に戻る
					if (!host->isPlaing || sc.valuesDirty)
					{
						for (size_t i = 0; i < sc.behaviors.size(); ++i)
							sc.behaviors[i]->ApplyValues(sc.values[sc.scriptNames[i]]);
						sc.valuesDirty = false;
					}

					// OnUpdate はここでは呼ばない。RuntimeScene の ScriptSystem::Update が
					// OnStart / Invoke / enabled を見たうえで呼ぶ。ここでも呼ぶと1フレームに2回動き、
					// GetKeyDown が2回効いたり、移動やタイマーが2倍速になったりする
				});
		break;
	case CR_UNLOAD:
		OutputDebugStringA("[Scripts] UNLOAD\n");
		if (host->world)
			host->world->Each<ScriptComponent>([](Entity, ScriptComponent& sc) {
			sc.behaviors.clear();
				});
		break;
	case CR_CLOSE:
		if (host->world) host->world->Each<ScriptComponent>([](Entity, ScriptComponent& sc) {
			sc.behaviors.clear();
			});
		break;
	default:
		break;
	}

	return 0;
}
