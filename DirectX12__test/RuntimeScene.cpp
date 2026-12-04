#include "RuntimeScene.hpp"
#include "SceneSerializer.hpp"
#include "Logger.hpp"
#include "RenderTexture.hpp"
#include "Mesh.hpp"
#include "Material.hpp"
#include "PlayState.hpp"
#include "Profiler.hpp"
#include "GpuProfiler.hpp"
#include "EntityClone.hpp"
#include "GpuParticleSystem.hpp"
#include "Time.hpp"

RuntimeScene::RuntimeScene(std::string sceneFilePath, const ComPtr<ID3D12Device>& device, const ComPtr<ID3D12PipelineState>& linePso)
	: m_SceneFilePath(std::move(sceneFilePath)),
	m_Device(device), m_LinePso(linePso)
{
}

void RuntimeScene::OnLoad()
{
	// 既に初期化が終わってる場合は
	// 二重ロードを防ぐために処理しない
	if (m_Initialized)
	{
		return;
	}

	s_Current = this;

	LOG->LogInfo("RuntimeScene : Loading...");

	m_DebugLineRenderer.Init(m_Device, m_LinePso, APP->GetLineDepthPso());
	m_BeamRenderer.Init(m_Device, APP->GetBeamPso());

	// 実行中に初めて付くことのある型の入れ物を先に作る(World::ReserveStorage の説明を参照)。
	// 骨入りのモデルは読み込みが終わってから AnimatorComponent が付くので、
	// 骨入りのモデルが1つも無いシーンでスクリプトが差し替えると、遊んでいる最中に表が組み替わる
	m_World.ReserveStorage<AnimatorComponent>();
	m_World.ReserveStorage<KawaiiPhysicsComponent>();
	m_World.ReserveStorage<MmdPhysicsComponent>();

	if (!m_SceneFilePath.empty())
	{
		if (!SceneSerializer::Load(*this, m_SceneFilePath))
		{
			LOG->LogWarning("RuntimeScene : シーン読み込みに失敗しました : " + m_SceneFilePath);
		}
	}

	EnsureEssentials();

	// -----------------------------//
	//  アイコン用マテリアルの作成  //
	// -----------------------------//
	m_IconQuad.CreateQuad(APP->GetDevice());

	// UI は y が下向きの画面座標で描くので、V を入れ替えた板を使う(そのままだと画像が上下逆になる)
	m_UIQuad.CreateQuad(APP->GetDevice(), true);

	m_CameraIcon = std::make_shared<Material>();
	m_CameraIcon->Init();
	m_CameraIcon->SetTextureFromFile(EngineAssetPath(L"Icons/CameraIcon.png").wstring());

	m_LightIcon = std::make_shared<Material>();
	m_LightIcon->Init();
	m_LightIcon->SetTextureFromFile(EngineAssetPath(L"Icons/LightIcon.png").wstring());
	n_IconReady = true;

	// -----------------------------//
	//      スカイボックスの用意    //
	// -----------------------------//
	m_SkyboxCube.CreateCube(APP->GetDevice());
	ApplySkybox();

	// -----------------------------//
	// 花火のシステムの初期化		// 
	// -----------------------------//
	m_FireworkSystem.Init();
	m_FireworkSystem.SetSoundCallback(
		[this](const float3& pos, int type)
		{
			(void)pos;
			//m_SePlayer.Play("Assets/Audio/FireworkBurst.wav", 0.6f);
		});
	m_FireworkBeamRenderer.Init(m_Device, APP->GetFireworkPso());

	m_Initialized = true;
	LOG->LogInfo("RuntimeScene : Loaded");
}

void RuntimeScene::OnUnload()
{
	LOG->LogInfo("RuntimeScene : Unloading...");

	// ここでメッシュやテクスチャが解放される。
	// GPUがまだ参照しているまま捨てるとデバイスロスト(DRED PageFault)になるので、
	// アンロードの直前で必ず待つ。
	// アンロードはキュー経由で遅れて実行されるため、遷移を要求した側で待っても間に合わない
	APP->WaitForGPUIdle();

	ResetWorld();
	m_Initialized = false;
}

void RuntimeScene::EnsureEssentials()
{

	bool hasMain = false, hasEditor = false, hasLight = false;
	m_World.Each<CameraComponent>([&](Entity, CameraComponent& c) {
		if (c.cameraType == CameraComponent::CameraType::Main)      hasMain = true;
		if (c.cameraType == CameraComponent::CameraType::Secondary) hasEditor = true;
		});
	m_World.Each<LightComponent>([&](Entity, LightComponent&) { hasLight = true; });

	if (!hasMain)
	{
		// -------------------------------------//
		//	メインカメラとメインライトの作成	//
		// -------------------------------------//
		auto camera = m_World.CreateEntity();
		auto& tr = m_World.AddComponent(camera, TransformComponent{});
		m_World.AddComponent(camera, NameComponent{ "MainCamera" });
		auto& maincamera = m_World.AddComponent(camera, CameraComponent{});
		tr.position = { 0.0f, 5.0f, 0.0f };
		maincamera.cameraType = CameraComponent::CameraType::Main;
		m_World.AddComponent(camera, FreeLookComponent{});
		tr.RebuildWorld();
	}

	if (!hasLight)
	{
		// ライトの作成
		auto light = m_World.CreateEntity();
		auto& tr = m_World.AddComponent(light, TransformComponent{});
		tr.position.y = 10.0f;
		m_World.AddComponent(light, NameComponent{ "Directional Light" });
		auto& lightComp = m_World.AddComponent(light, LightComponent{});
		lightComp.type = LightComponent::LightType::Directional;
		lightComp.color = { 1.0f, 1.0f, 1.0f, 1.0f };
		lightComp.intensity = 1.0f;
		lightComp.direction = { -0.5f, -1.0f, -0.5f };
	}

	if (!hasEditor)
	{
		// -------------------------- //
		//  エディター用カメラの作成  //
		// -------------------------- //
		auto editcam = m_World.CreateEntity();
		auto& t = m_World.AddComponent(editcam, TransformComponent{});
		m_World.AddComponent(editcam, NameComponent{ "EditorCamera" });
		auto& editCameraComp = m_World.AddComponent(editcam, CameraComponent{});
		editCameraComp.cameraType = CameraComponent::CameraType::Secondary;
		auto& freeLook = m_World.AddComponent(editcam, FreeLookComponent{});
		t.position = { 0.0f, 5.0f, -10.0f };
		freeLook.Enabled = true;
		t.RebuildWorld();
	}
}

void RuntimeScene::Update(float deltatime)
{
	if (!m_ScriptSystemStarted)
	{
		m_ScriptSystem.Start(m_World);
		m_ScriptSystemStarted = true;
	}

	// UIのクリック判定はスクリプトより前。押した結果を同じフレームで拾えるようにする。
	// マウス座標はウィンドウ空間そのまま。エディタのビューポート内に縮小表示している間は
	// ずれるので、Play中だけ受け付ける
	m_UIButtonSystem.Update(m_World,
		(float)WINDOW_WIDTH, (float)WINDOW_HEIGHT,
		(float)INPUT->GetMouseX(), (float)INPUT->GetMouseY(),
		PLAY.isPlaying());

	{ PROFILE_SCOPE("Script"); m_ScriptSystem.Update(m_World, deltatime); }
	m_SpinSystem.Update(m_World, deltatime);
	m_AudioSystem.Update(m_World, PLAY.isPlaying(),
		PLAY.GetCurrentMode() == EngineMode::PAUSE);
	m_MusicSyncSystem.Update(m_World, PLAY.isPlaying());

	{ PROFILE_SCOPE("LightSystem"); m_LightSystem.Apply(m_World); }
	m_FreeLookSystem.Update(m_World, deltatime, CameraComponent::CameraType::Secondary);
	m_CameraAnimationSystem.Update(m_World, deltatime,PLAY.isPlaying());
	m_FollowCameraSystem.Update(m_World, deltatime,PLAY.isPlaying());
	m_Terrain.Update(m_World);
	{ PROFILE_SCOPE("Transform"); m_TransformSystem.Update(m_World); }
	m_CameraSystem.Update(m_World, RenderSettings::Get().gameAspect);
	{ PROFILE_SCOPE("Animator+Physics"); m_AnimatorSystem.Update(m_World, deltatime); }
	{ PROFILE_SCOPE("Firework"); m_FireworkSystem.Update(deltatime); }

	//// --- ワールド各所へ花火を打ち上げる ---
	//static float acc = 0.0f; acc += deltatime;
	//if (acc > 0.7f) {                       // 0.7秒ごとに一発
	//	acc = 0.0f;

	//	const FireworkSystem::Shape shapes[] = {
	//		FireworkSystem::Shape::Peony,  FireworkSystem::Shape::Willow,
	//		FireworkSystem::Shape::Ring,   FireworkSystem::Shape::Heart,
	//		FireworkSystem::Shape::Senrin, FireworkSystem::Shape::Text };

	//	// 発射位置をワールドに散らす(半径 R の円内、地面 y=0 から）
	//	const float R = 10.0f;
	//	const float px = ((rand() % 2000) / 1000.0f - 1.0f) * R; // -R..R
	//	const float pz = ((rand() % 2000) / 1000.0f - 1.0f) * R;
	//	const float3 launchPos{ px, 0.0f, pz };

	//	// 鮮やかな色に寄せる(彩度低い暗色を避ける)
	//	static const float3 palette[] = {
	//		{1.0f, 0.25f, 0.25f}, {0.25f, 0.6f, 1.0f}, {1.0f, 0.85f, 0.2f},
	//		{0.4f, 1.0f, 0.4f},   {1.0f, 0.4f, 1.0f},  {0.3f, 1.0f, 1.0f} };
	//	const float3 color = palette[rand() % 6];

	//	const auto shape = shapes[rand() % 6];
	//	m_FireworkSystem.Launch(launchPos, shape, color,
	//		shape == FireworkSystem::Shape::Text ? "HALO" : "");
	//}
}

void RuntimeScene::FixedUpdate(float fixedDeltatime)
{
	m_ScriptSystem.FixedUpdate(m_World, fixedDeltatime);
	(void)fixedDeltatime;
}

void RuntimeScene::LateUpdate(float deltatime)
{
	m_ScriptSystem.LateUpdate(m_World, deltatime);
	(void)deltatime;

	// GameAPI::Clone で複製した物のスクリプトをここで付ける。
	// スクリプトの更新中に足すと、走査中のスクリプト一覧が組み替わって壊れる
	EntityClone::FlushPending(m_World);

	// GameAPI::Destroy の予約をここで消化する。
	// 更新中に消すとストレージの走査が壊れるのでフレーム末に回している
	if (m_World.HasPendingDestroy())
	{
		m_ScriptSystem.NotifyPendingDestroy(m_World);   // 消える前に OnDestroy
		m_World.FlushDestroyQueue();
	}
}

void RuntimeScene::PauseUpdate(float deltatime)
{
	// ポーズ中に動かすのは UI とメニュー用スクリプトだけ。
	// アニメーション/物理/タイムライン/カメラアニメは止めたままにする
	m_UIButtonSystem.Update(m_World,
		(float)WINDOW_WIDTH, (float)WINDOW_HEIGHT,
		(float)INPUT->GetMouseX(), (float)INPUT->GetMouseY(),
		true);

	m_ScriptSystem.UpdateDuringPause(m_World, deltatime);

	// 曲は位置を保ったまま止めておく
	m_AudioSystem.Update(m_World, false, true);
}

void RuntimeScene::PublishFrameObjects()
{
#ifdef _FRAMEPIPELINE
	// Game フェーズの最後に、そのフレームで確定したカメラとライトを積む。
	// これ以降 Render 側は World を直接読まずに済む
	FramePipeline* fp = GetFrameThreadPipelineNullable();
	if (fp == nullptr)
	{
		return;
	}

	fp->AddFrameObject<FO_Light>(FO_Light{ m_LightSystem.GetLightData() });

	RenderSystem::Publish(m_World, *fp);

	m_World.Each<CameraComponent>([&](Entity entity, CameraComponent& camera)
		{
			float3 position{ 0.0f, 0.0f, 0.0f };
			if (m_World.HasComponent<TransformComponent>(entity))
			{
				position = m_World.GetComponent<TransformComponent>(entity).position;
			}

			fp->AddFrameObject<FO_Camera>(FO_Camera{
				static_cast<FO_CameraType>(camera.cameraType),
				camera.view,
				camera.proj,
				position,
				camera.nearZ,
				camera.farZ });
		});
#endif
}

void RuntimeScene::Draw(const RenderContext& renderContext)
{
	RenderContext context = renderContext;

	const CameraComponent::CameraType wantType =
		context.isSceneView ? CameraComponent::CameraType::Secondary
		: CameraComponent::CameraType::Main;

	// 被写界深度が後段で使う。カメラの取得経路が2つあるのでここへ引き上げておく
	float camNearZ = 0.1f;
	float camFarZ = 100.0f;

#ifdef _FRAMEPIPELINE
	FramePipeline* fp = GetFrameThreadPipelineNullable();
	if (fp != nullptr)
	{
		// ---- FrameObject 経路: World を読まずにこのフレームの確定値だけを使う ----
		if (const FO_Light* light = fp->GetFrameObject<FO_Light>())
		{
			context.lightCb = light->cb;
		}

		const FO_CameraType want = static_cast<FO_CameraType>(wantType);
		const FO_Camera* cam = nullptr;
		const FO_Camera* fallback = nullptr;

		// リストは登録の逆順で回るので、最初に見つかったものが
		// 「最後に登録されたカメラ」になる(従来の Each と同じ勝ち方)
		fp->ForEachFrameObject<FO_Camera>([&](const FO_Camera& c)
			{
				if (c.type == want) { if (!cam)      cam = &c; }
				else                { if (!fallback) fallback = &c; }
			});

		if (!cam) cam = fallback;

		if (cam)
		{
			context.view = cam->view;
			context.projection = cam->projection;
			camNearZ = cam->nearZ;
			camFarZ = cam->farZ;
		}

		fp->FixFrameObject<FO_Camera>();
		fp->FixFrameObject<FO_Light>();
	}
	else
#endif
	{
		// ---- 従来経路(_FRAMEPIPELINE 無効時、およびスコープ外からの描画) ----
		context.lightCb = m_LightSystem.GetLightData();

		const CameraComponent* cam = nullptr;
		const CameraComponent* fallback = nullptr;

		m_World.Each<CameraComponent>([&](Entity, CameraComponent& camera)
			{
				if (camera.cameraType == wantType) cam = &camera;
				else                               fallback = &camera;
			});

		if (!cam) cam = fallback;

		if (cam)
		{
			context.view = cam->view;
			context.projection = cam->proj;
			camNearZ = cam->nearZ;
			camFarZ = cam->farZ;
		}
	}

	// ---- Async Compute: GPU Particle Simulation (Compute Queue で非同期並行実行) ----
	{
		DirectX::XMMATRIX v = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&context.view));
		DirectX::XMMATRIX p = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&context.projection));
		DirectX::XMMATRIX vp = DirectX::XMMatrixMultiply(v, p);
		DirectX::XMFLOAT4X4 vpMat;
		DirectX::XMStoreFloat4x4(&vpMat, vp);

		DirectX::XMMATRIX invV = DirectX::XMMatrixInverse(nullptr, v);
		DirectX::XMFLOAT4X4 invVMat;
		DirectX::XMStoreFloat4x4(&invVMat, invV);

		DirectX::XMFLOAT3 camPos = { invVMat._41, invVMat._42, invVMat._43 };
		DirectX::XMFLOAT3 camRight = { invVMat._11, invVMat._12, invVMat._13 };
		DirectX::XMFLOAT3 camUp = { invVMat._21, invVMat._22, invVMat._23 };

		GpuParticleSystem::Get().DispatchAsyncCompute(
			TIME->GetDeltaTime(),
			TIME->GetTotalTime(),
			vpMat,
			camPos,
			camRight,
			camUp,
			context.frameIndex
		);
	}

	// ビューポート用レンダーテクスチャへの描画設定
	if (renderContext.viewportRenderTexture != nullptr &&
		renderContext.viewportRenderTexture->IsValid())
	{
		auto renderTexture = renderContext.viewportRenderTexture;
		auto* commandList = context.CommandList;

		// ピクセルシェーダーリソース → レンダーターゲット
		renderTexture->Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

		// シャドウマップの描画
		if (context.lightCb.shadowParams.y > 0.5f)
		{
			APP->GetShadowMap().BeginRender(commandList);
			PROFILE_SCOPE("Draw/Shadow");
			GPU_PROFILE_SCOPE(commandList, "Draw/Shadow");
			m_ShadowSystem.Draw(m_World, context, APP->GetShadowPso());
			APP->GetShadowMap().EndRender(commandList);
		}

		// ---- 平面反射(床への映り込み) ----
		// 床面でカメラを鏡像にして、ReflectionCaster だけを別RTへ描く。
		// 平面鏡なので、床のピクセルに映る像は同じスクリーン位置の画素そのものになる
		{
			float planeY = 0.0f;
			float rscale = 0.5f;
			bool  useReflection = false;
			m_World.Each<PlanarReflectionComponent>(
				[&](Entity, PlanarReflectionComponent& pr)
				{
					if (useReflection || !pr.enabled) return;
					useReflection = true;
					planeY = pr.planeY;
					rscale = pr.resolutionScale;
				});

			if (useReflection)
			{
				PROFILE_SCOPE("Draw/Reflection");
				GPU_PROFILE_SCOPE(commandList, "Draw/Reflection");

				APP->SetReflectionScale(rscale);
				APP->EnsureReflectionTarget();

				auto& reflectRT = APP->GetReflectionRT();
				if (reflectRT.IsValid())
				{
					reflectRT.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

					auto reflRtv = reflectRT.GetRTV();
					auto reflDsv = APP->GetReflectionDSV();
					commandList->OMSetRenderTargets(1, &reflRtv, FALSE, &reflDsv);

					// 反射RTはウィンドウ全体ぶん。床を実際にラスタライズする
					// 解像度に対応する左上のサブ矩形だけを使う(床シェーダーのUVがこの前提)。
					// 本描画は HDRシーン(ウィンドウ解像度)へ fullvp で行うので、
					// ここもシーンRTではなく HDRシーンのサイズに合わせる。
					// ずらすと床に映る像が拡大されて別の位置に出る
					const UINT sw = APP->GetHdrScene().GetWidth();
					const UINT sh = APP->GetHdrScene().GetHeight();
					const UINT rw = (std::min)(reflectRT.GetWidth(),
						(std::max)(1u, static_cast<UINT>(sw * rscale)));
					const UINT rh = (std::min)(reflectRT.GetHeight(),
						(std::max)(1u, static_cast<UINT>(sh * rscale)));

					D3D12_VIEWPORT rvp{ 0.0f, 0.0f, (float)rw, (float)rh, 0.0f, 1.0f };
					D3D12_RECT rsc{ 0, 0, (LONG)rw, (LONG)rh };
					commandList->RSSetViewports(1, &rvp);
					commandList->RSSetScissorRects(1, &rsc);

					// 反射RTはウィンドウ全体ぶんあるが、使うのは左上のサブ矩形だけ。
					// 全面をクリアすると使わない領域まで毎フレーム塗ることになる
					const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
					commandList->ClearRenderTargetView(reflRtv, clearColor, 1, &rsc);
					commandList->ClearDepthStencilView(reflDsv,
						D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &rsc);

					// 床面で鏡像にしたビュー行列。射影は据え置きでよい
					RenderContext reflCtx = context;
					reflCtx.viewport = &rvp;
					reflCtx.scissorRect = &rsc;
					const auto mirror = DirectX::XMMatrixReflect(
						DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, -planeY));
					DirectX::XMStoreFloat4x4(&reflCtx.view,
						mirror * DirectX::XMLoadFloat4x4(&context.view));

					commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());

					// 鏡像は巻き順が反転するので、前面カリングのPSOで描く
					std::string mirrorPass = "SkinnedToonMirror";
					m_RenderSystem.Draw(m_World, reflCtx,
						APP->GetPipelineStateByName(mirrorPass), DrawFilter::REFLECTION);

					reflectRT.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
				}
			}
		}

		auto rtvHandle = renderTexture->GetRTV();
		auto dsvHandle = renderContext.depthStencilView;

		commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());

		// --- ボーン行列パレット(b4)を単位行列でバインド（両モード共通）---
		if (renderContext.cbAllocator)
		{
			static BoneCB s_IdentityBones = [] {
				BoneCB cb{};
				DirectX::XMFLOAT4X4 id;
				DirectX::XMStoreFloat4x4(&id, DirectX::XMMatrixIdentity());
				for (auto& m : cb.boneMatrices) m = id;
				return cb;
				}();

			const UINT slot = renderContext.frameIndex % RTV_NUM;
			auto b4 = renderContext.cbAllocator->Allocate(slot, &s_IdentityBones, sizeof(BoneCB));
			if (b4) commandList->SetGraphicsRootConstantBufferView(5, b4);
		}

		const bool deferred = RenderSettings::Get().deferred;

		if (deferred)
		{
			// ---- 不透明 -> G-Buffer ----
			const UINT fw = APP->GetHdrScene().GetWidth();
			const UINT fh = APP->GetHdrScene().GetHeight();
			D3D12_VIEWPORT fullvp{ 0.0f,0.0f, (float)fw, (float)fh, 0.0f, 1.0f };
			D3D12_RECT fullsc{ 0,0, (LONG)fw, (LONG)fh };

			APP->GetHdrScene().Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
			auto hdrRtv = APP->GetHdrScene().GetRTV();

			APP->BeginGeometryPass();
			commandList->RSSetViewports(1, &fullvp);
			commandList->RSSetScissorRects(1, &fullsc);
			// トゥーンはG-Bufferに入れない(PBRで塗られてランプもリムも失われる)
			{
				PROFILE_SCOPE("Draw/GBuffer");
				GPU_PROFILE_SCOPE(commandList, "Draw/GBuffer");
				m_RenderSystem.Draw(m_World, context, APP->GetGBufferPso(), DrawFilter::OPAQUE_NOTOON);

				// グリッドは深度が正しい解像度で有効なここで描く。
				// ポスト合成後のデバッグパスは 1280x720 固定で深度と食い違う
				if (context.isSceneView)
				{
					m_DebugLineRenderer.Begin();
					DrawGrid();
					m_DebugLineRenderer.Draw(context, APP->GetLineHdrDepthPso().Get());
				}
			}

			// ---- ライティング -> HDR(R16F) ----
			{
				PROFILE_SCOPE("Draw/DeferredLighting");
				GPU_PROFILE_SCOPE(commandList, "Draw/DeferredLighting");
				APP->DeferredLightingPass(context, hdrRtv, fullvp, fullsc);
			}

			// ---- ここから Bloom の手前。スカイボックス/トゥーン/半透明まで
			//      すべて HDR(R16F) へ描き込み、同じトーンマップとブルームを通す。
			//      LDR へ焼いた後に重ねるとキャラだけ別のトーンカーブになり、
			//      ステージのブルームもシルエットに掛からず切り抜きに見える ----
			commandList->OMSetRenderTargets(1, &hdrRtv, FALSE, &dsvHandle);
			commandList->RSSetViewports(1, &fullvp);
			commandList->RSSetScissorRects(1, &fullsc);
			commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());

			// フォワード描画を HDR 用 PSO(@Hdr) へ向ける
			context.psoSuffix = HDR_PASS_SUFFIX;

			// b4 再バインド
			if (renderContext.cbAllocator)
			{
				static BoneCB s_IdentityBones = [] {
					BoneCB cb{};
					DirectX::XMFLOAT4X4 id;
					DirectX::XMStoreFloat4x4(&id, DirectX::XMMatrixIdentity());
					for (auto& m : cb.boneMatrices) m = id;
					return cb;
					}();
				const UINT slot = renderContext.frameIndex % RTV_NUM;
				auto b4 = renderContext.cbAllocator->Allocate(slot, &s_IdentityBones, sizeof(BoneCB));
				if (b4) commandList->SetGraphicsRootConstantBufferView(5, b4);
			}

			// skybox（深度==1の背景へ。深度は不透明ジオメトリのものが入っている）
			if (m_SkyBox)
			{
				float4x4 identity;
				DirectX::XMStoreFloat4x4(&identity, DirectX::XMMatrixIdentity());
				m_SkyBox->Apply(context.CommandList, identity, context.view, context.projection,
					false, context.frameIndex, context.cbAllocator, "", APP->GetSkyHdrPso());
				m_SkyboxCube.Draw(context.CommandList);
			}

			// トゥーンをフォワードで重ねる。@Hdr パスなので描き先は HDR シーン
			{
				PROFILE_SCOPE("Draw/Toon(Forward)");
				GPU_PROFILE_SCOPE(commandList, "Draw/Toon(Forward)");
				m_RenderSystem.Draw(m_World, context, nullptr, DrawFilter::OPAQUE_TOON);
			}

			// 半透明
			{
				PROFILE_SCOPE("Draw/Transparent");
				GPU_PROFILE_SCOPE(commandList, "Draw/Transparent");
				m_RenderSystem.Draw(m_World, context, nullptr, DrawFilter::TRANSPARENTONLY);
			}

			// レーザービームも HDR のまま(ブルームの芯になる)
			DrawLaserBeams(context, APP->GetBeamHdrPso());

			// DirectX 12 Async Compute GPU パーティクル描画 (HDR加算合成、Bloomの芯になる)
			GpuParticleSystem::Get().Render(commandList, context);

			// 以降のデバッグ線/UI は素の LDR パスへ戻す
			context.psoSuffix = "";

			// ---- Bloom + トーンマップ合成 -> renderTexture(R8) ----
			{
				PROFILE_SCOPE("Draw/Bloom");
				GPU_PROFILE_SCOPE(commandList, "Draw/Bloom");
				APP->PostProcessBloom(rtvHandle,
					*renderContext.viewport, *renderContext.scissorRect);
			}

			commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);
			if (renderContext.viewport)    commandList->RSSetViewports(1, renderContext.viewport);
			if (renderContext.scissorRect) commandList->RSSetScissorRects(1, renderContext.scissorRect);
			commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());
		}
		else
		{
			// ===== フォワード =====
			// HDRシーン(R16F)へ描いてから Bloom + トーンマップを通す。
			// ここを LDR に直接描くと、ポストが丸ごと掛からず
			// ステージもキャラも素のまま = 境界がまったく馴染まない
			auto& hdr = APP->GetHdrScene();
			const UINT fw = hdr.GetWidth();
			const UINT fh = hdr.GetHeight();
			D3D12_VIEWPORT fullvp{ 0.0f,0.0f, (float)fw, (float)fh, 0.0f, 1.0f };
			D3D12_RECT fullsc{ 0,0, (LONG)fw, (LONG)fh };

			hdr.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
			auto hdrRtv = hdr.GetRTV();

			commandList->OMSetRenderTargets(1, &hdrRtv, FALSE, &dsvHandle);
			commandList->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
			commandList->RSSetViewports(1, &fullvp);
			commandList->RSSetScissorRects(1, &fullsc);

			hdr.Clear(commandList, { 0.2f, 0.2f, 0.2f, 1.0f });

			// フォワード描画を HDR 用 PSO(@Hdr) へ向ける
			context.psoSuffix = HDR_PASS_SUFFIX;

			if (m_SkyBox)
			{
				PROFILE_SCOPE("Draw/Skybox");
				GPU_PROFILE_SCOPE(commandList, "Draw/Skybox");
				float4x4 identity;
				DirectX::XMStoreFloat4x4(&identity, DirectX::XMMatrixIdentity());
				m_SkyBox->Apply(context.CommandList, identity, context.view, context.projection,
					false, context.frameIndex, context.cbAllocator, "", APP->GetSkyHdrPso());
				m_SkyboxCube.Draw(context.CommandList);
			}

			{
				PROFILE_SCOPE("Draw/Forward(All)");
				GPU_PROFILE_SCOPE(commandList, "Draw/Forward(All)");
				m_RenderSystem.Draw(m_World, context);   // 従来通り全部

				// グリッドは深度が正しい解像度で有効なここで描く。
				// ポスト合成後のデバッグパスは 1280x720 固定で深度と食い違う
				if (context.isSceneView)
				{
					m_DebugLineRenderer.Begin();
					DrawGrid();
					m_DebugLineRenderer.Draw(context, APP->GetLineHdrDepthPso().Get());
				}
			}

			// DirectX 12 Async Compute GPU パーティクル描画 (HDR加算合成、Bloomの芯になる)
			GpuParticleSystem::Get().Render(commandList, context);

			// 以降のデバッグ線/UI は素の LDR パスへ戻す
			context.psoSuffix = "";

			// ---- Bloom + トーンマップ合成 -> renderTexture(R8) ----
			{
				PROFILE_SCOPE("Draw/Bloom");
				GPU_PROFILE_SCOPE(commandList, "Draw/Bloom");
				APP->PostProcessBloom(rtvHandle,
					*renderContext.viewport, *renderContext.scissorRect);
			}

			commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);
			if (renderContext.viewport)    commandList->RSSetViewports(1, renderContext.viewport);
			if (renderContext.scissorRect) commandList->RSSetScissorRects(1, renderContext.scissorRect);
			commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());
		}

		// ---- 3D空間フォグ ----
		// 不透明・半透明を描き終え、被写界深度の前に空間の空気層を合成する
		{
			const SpatialFogComponent* fog = nullptr;
			m_World.Each<SpatialFogComponent>(
				[&](Entity, SpatialFogComponent& f)
				{
					if (fog == nullptr && f.enabled && f.density > 0.0f) fog = &f;
				});

			if (fog != nullptr)
			{
				PROFILE_SCOPE("Draw/SpatialFog");
				GPU_PROFILE_SCOPE(commandList, "Draw/SpatialFog");

				SpatialFogCB fcb{};
				const DirectX::XMMATRIX viewMat = DirectX::XMLoadFloat4x4(&context.view);
				const DirectX::XMMATRIX projMat = DirectX::XMLoadFloat4x4(&context.projection);
				const DirectX::XMMATRIX vpMat   = DirectX::XMMatrixMultiply(viewMat, projMat);
				const DirectX::XMMATRIX invVP   = DirectX::XMMatrixInverse(nullptr, vpMat);
				DirectX::XMStoreFloat4x4(&fcb.invViewProj, DirectX::XMMatrixTranspose(invVP));

				const DirectX::XMMATRIX invV = DirectX::XMMatrixInverse(nullptr, viewMat);
				float4x4 invVMat{};
				DirectX::XMStoreFloat4x4(&invVMat, invV);

				fcb.fogColor  = float4(fog->fogColor.x, fog->fogColor.y, fog->fogColor.z, fog->density);
				fcb.fogParams = float4(fog->startDistance, fog->heightFalloff, fog->baseHeight, fog->maxOpacity);
				fcb.inscatterColor = float4(
					fog->inscatteringColor.x,
					fog->inscatteringColor.y,
					fog->inscatteringColor.z,
					fog->inscatteringIntensity);

				// シーン内の最初のディレクショナルライト方向を取得して太陽散乱の軸にする
				float3 sunDir = float3(0.3f, 0.6f, -0.7f);
				const int numLights = (int)context.lightCb.lightCount.x;
				for (int li = 0; li < numLights; ++li)
				{
					if ((int)context.lightCb.lights[li].param.x == 0)
					{
						float3 d = float3(
							-context.lightCb.lights[li].dir.x,
							-context.lightCb.lights[li].dir.y,
							-context.lightCb.lights[li].dir.z);
						float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
						if (len > 1e-4f) sunDir = float3(d.x / len, d.y / len, d.z / len);
						break;
					}
				}
				fcb.inscatterParams = float4(sunDir.x, sunDir.y, sunDir.z, fog->anisotropy);
				fcb.noiseParams     = float4(fog->noiseAmount, fog->noiseScale, TIME->GetTotalTime() * fog->windSpeed, 0.0f);
				fcb.cameraPos       = float4(invVMat._41, invVMat._42, invVMat._43, TIME->GetTotalTime());
				fcb.uvScale         = float4(
					(float)renderTexture->GetWidth() / (float)WINDOW_WIDTH,
					(float)renderTexture->GetHeight() / (float)WINDOW_HEIGHT,
					(float)APP->GetHdrScene().GetWidth() / (float)WINDOW_WIDTH,
					(float)APP->GetHdrScene().GetHeight() / (float)WINDOW_HEIGHT);

				APP->SpatialFogPass(*renderTexture,
					renderTexture->GetWidth(), renderTexture->GetHeight(), fcb);

				commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);
				if (renderContext.viewport)    commandList->RSSetViewports(1, renderContext.viewport);
				if (renderContext.scissorRect) commandList->RSSetScissorRects(1, renderContext.scissorRect);
				commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());
			}
		}

		// ---- 被写界深度 ----
		// 不透明・半透明を描き終えた時点でかける。デバッグ線やUIはボケさせない
		{
			const DepthOfFieldComponent* dof = nullptr;
			m_World.Each<DepthOfFieldComponent>(
				[&](Entity, DepthOfFieldComponent& d)
				{
					if (dof == nullptr && d.enabled && d.maxBlur > 0.0f) dof = &d;
				});

			if (dof != nullptr)
			{
				PROFILE_SCOPE("Draw/DoF");
				GPU_PROFILE_SCOPE(commandList, "Draw/DoF");

				DofCB cb{};
				cb.focus = float4(dof->focusDistance, dof->focusRange,
					dof->maxBlur, dof->falloff);
				// zw は深度テクスチャ側の uvScale。本描画は HDRシーン(ウィンドウ全面)
				// へ行うので、深度もウィンドウ全面に入っている。カラー側(cb.uv)とは
				// サブ矩形の大きさが違うので別々に渡す
				cb.proj = float4(camNearZ, camFarZ,
					(float)APP->GetHdrScene().GetWidth() / (float)WINDOW_WIDTH,
					(float)APP->GetHdrScene().GetHeight() / (float)WINDOW_HEIGHT);

				// 中間RTはウィンドウ全体ぶん。今描いている範囲だけを使うので、
				// サンプル位置に シーンRT/ウィンドウ を掛けて合わせる
				cb.uv.x = (float)renderTexture->GetWidth() / (float)WINDOW_WIDTH;
				cb.uv.y = (float)renderTexture->GetHeight() / (float)WINDOW_HEIGHT;

				APP->DepthOfFieldPass(*renderTexture,
					renderTexture->GetWidth(), renderTexture->GetHeight(), cb);

				// ポストパスがRT/ビューポートを付け替えたので戻す
				commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);
				if (renderContext.viewport)    commandList->RSSetViewports(1, renderContext.viewport);
				if (renderContext.scissorRect) commandList->RSSetScissorRects(1, renderContext.scissorRect);
				commandList->SetGraphicsRootSignature(APP->GetRootSignature().Get());
			}
		}

		// ===== デバッグライン / ビーム / UI（両モード共通・現在バインド中のRTへ）=====
		GPU_PROFILE_SCOPE(commandList, "Draw/Debug+UI");
		m_DebugLineRenderer.Begin();
		if (context.isSceneView) { DrawLight(); DrawGizmos(context); DrawColliders(); DrawKawaiiPhysics(); }
		for (const auto& line : m_DebugLines)
			m_DebugLineRenderer.AddLine(line.start, line.end, line.color);
		m_DebugLineRenderer.Draw(context);
		DrawLaserBeams(context);
		m_DebugLines.clear();
		m_CanvasRenderSystem.Draw(m_World, context, m_UIQuad, APP->GetUIPso(),
			(float)WINDOW_WIDTH, (float)WINDOW_HEIGHT);

		// renderTexture → PIXEL_SHADER_RESOURCE（ImGui表示用）
		renderTexture->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	}
	else
	{
		// skybox描画
		if (m_SkyBox)
		{
			float4x4 identity;
			DirectX::XMStoreFloat4x4(&identity, DirectX::XMMatrixIdentity());
			m_SkyBox->Apply(
				context.CommandList, identity, context.view, context.projection,
				false, context.frameIndex, context.cbAllocator, "",
				APP->GetSkyPso());
			m_SkyboxCube.Draw(context.CommandList);
		}

		// 通常描画（メインレンダーターゲット）
		m_RenderSystem.Draw(m_World, context,nullptr);

		// デバッグラインの描画
		m_DebugLineRenderer.Begin();
		if (context.isSceneView) {
			DrawGrid();
			DrawLight();
			DrawGizmos(context);
			DrawColliders();
		}

		for (const auto& line : m_DebugLines)
		{
			m_DebugLineRenderer.AddLine(line.start, line.end, line.color);
		}
		m_DebugLineRenderer.Draw(context);
		//{
		//	DirectX::XMVECTOR det;
		//	const auto iv = DirectX::XMMatrixInverse(&det, DirectX::XMLoadFloat4x4(&context.view));
		//	float3 camRight, camUp;
		//	DirectX::XMStoreFloat3(&camRight, iv.r[0]);
		//	DirectX::XMStoreFloat3(&camUp, iv.r[1]);

		//	m_FireworkBeamRenderer.Begin();
		//	m_FireworkSystem.Emit(m_FireworkBeamRenderer, camRight, camUp);
		//	m_FireworkBeamRenderer.Draw(context);
		//}
		m_BeamRenderer.Draw(context);
		DrawLaserBeams(context);

		m_DebugLines.clear();

		m_CanvasRenderSystem.Draw(m_World, context, m_UIQuad, APP->GetUIPso(),
			(float)WINDOW_WIDTH, (float)WINDOW_HEIGHT);
	}
}

void RuntimeScene::DrawGizmos(const RenderContext& renderContext)
{
	if (!n_IconReady || renderContext.CommandList == nullptr) return;

	// view行列からカメラのワールド軸を復元（ビルボード用）
	const float4x4& v = renderContext.view;
	const float3 right = { v._11, v._21, v._31 };
	const float3 up = { v._12, v._22, v._32 };
	const float3 fwd = { v._13, v._23, v._33 };

	const float iconSize = 1.0f;

	auto billboard = [&](const float3& pos) -> float4x4
		{
			float4x4 w{};
			w._11 = right.x * iconSize; w._12 = right.y * iconSize; w._13 = right.z * iconSize; w._14 = 0.0f;
			w._21 = up.x * iconSize; w._22 = up.y * iconSize; w._23 = up.z * iconSize; w._24 = 0.0f;
			w._31 = fwd.x;            w._32 = fwd.y;            w._33 = fwd.z;            w._34 = 0.0f;
			w._41 = pos.x;            w._42 = pos.y;            w._43 = pos.z;            w._44 = 1.0f;
			return w;
		};

	auto* iconPso = DirectXApp::GetCurrent()->GetIconPso().Get();

	// カメラアイコン（FreeLookを持つEditorカメラは除外）
	m_World.Each<TransformComponent, CameraComponent>(
		[&](Entity e, TransformComponent& tr, CameraComponent&)
		{
			if (m_World.HasComponent<FreeLookComponent>(e)) return;
			const float4x4 world = billboard(tr.position);
			m_CameraIcon->Apply(renderContext.CommandList, world, renderContext.view, renderContext.projection,
				false, renderContext.frameIndex, renderContext.cbAllocator,"",iconPso);
			m_IconQuad.Draw(renderContext.CommandList);
		});

	// ライトアイコン
	m_World.Each<TransformComponent, LightComponent>(
		[&](Entity, TransformComponent& tr, LightComponent&)
		{
			const float4x4 world = billboard(tr.position);
			m_LightIcon->Apply(renderContext.CommandList, world, renderContext.view, renderContext.projection,
				false, renderContext.frameIndex, renderContext.cbAllocator,"",iconPso);
			m_IconQuad.Draw(renderContext.CommandList);
		});
}

void RuntimeScene::DrawGrid()
{
	constexpr int gridCount = 10;
	constexpr float gridSize = 1.0f;

	const float4 gridColor = { 0.5f, 0.5f, 0.5f, 1.0f };  // グリッドは薄くする
	const float half = (gridSize * gridCount) * 0.5f;

	for (int i = 0; i <= gridCount; ++i)
	{
		const float offset = -half + i * gridSize;

		// 第4引数 true = 深度テストあり。モデルの後ろに回ったグリッドは隠れる
		m_DebugLineRenderer.AddLine(float3{ offset, 0.0f, -half }, float3{ offset, 0.0f, half }, gridColor, true);
		m_DebugLineRenderer.AddLine(float3{ -half, 0.0f, offset }, float3{ half, 0.0f, offset }, gridColor, true);
	}
}

void RuntimeScene::DrawKawaiiPhysics()
{
	using namespace DirectX;

	// 円を1つ描く（法線 n に垂直な平面上）
	auto drawCircle = [this](const float3& center, const float3& n, float radius,
		const COLOR& color)
		{
			const XMVECTOR c = XMLoadFloat3(&center);
			const XMVECTOR axis = XMVector3Normalize(XMLoadFloat3(&n));

			// 軸に垂直な基底を作る
			XMVECTOR u = XMVector3Cross(axis, XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
			if (XMVectorGetX(XMVector3LengthSq(u)) < 1e-6f)
				u = XMVector3Cross(axis, XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f));
			u = XMVector3Normalize(u);
			const XMVECTOR v = XMVector3Cross(axis, u);

			constexpr int SEG = 16;
			float3 prev{};
			for (int i = 0; i <= SEG; ++i)
			{
				const float t = XM_2PI * i / SEG;
				const XMVECTOR p = XMVectorAdd(c,
					XMVectorScale(XMVectorAdd(XMVectorScale(u, cosf(t)),
						XMVectorScale(v, sinf(t))), radius));
				float3 cur; XMStoreFloat3(&cur, p);
				if (i > 0) m_DebugLineRenderer.AddLine(prev, cur, color);
				prev = cur;
			}
		};

	// ソルバはモデル空間で動く（global にワールド行列は掛かっていない）ので、
	// 描画するときだけエンティティのワールド行列を掛ける。
	m_World.Each<TransformComponent, KawaiiPhysicsComponent>(
		[&](Entity, TransformComponent& transform, KawaiiPhysicsComponent& kp)
		{
			if (!kp.debugDraw || !kp.impl) return;

			const XMMATRIX W = XMLoadFloat4x4(&transform.world);
			auto toWorld = [&W](const float3& p)
				{
					float3 o;
					XMStoreFloat3(&o, XMVector3Transform(XMLoadFloat3(&p), W));
					return o;
				};
			// スケールぶんだけ半径も換算する
			const float wscale = XMVectorGetX(XMVector3Length(W.r[0]));

			// --- チェーン（緑。支点から出る区間は黄色） --- //
			std::vector<KawaiiPhysics::DebugSegment> segs;
			kp.impl->GetDebugChains(segs);
			for (const auto& s : segs)
			{
				const COLOR col = s.crossLink
					? COLOR{ 1.0f, 0.35f, 0.85f, 1.0f }
					: s.anchor
					? COLOR{ 1.0f, 0.9f, 0.2f, 1.0f }
					: COLOR{ 0.2f, 1.0f, 0.3f, 1.0f };
				m_DebugLineRenderer.AddLine(toWorld(s.a), toWorld(s.b), col);
			}

			// --- 球コリジョン（水色。3面の円で表す） --- //
			const COLOR sphereCol{ 0.3f, 0.8f, 1.0f, 1.0f };
			for (const auto& sp : kp.impl->GetDebugSpheres())
			{
				const float3 c = toWorld(sp.center);
				const float r = sp.radius * wscale;
				drawCircle(c, float3{ 1,0,0 }, r, sphereCol);
				drawCircle(c, float3{ 0,1,0 }, r, sphereCol);
				drawCircle(c, float3{ 0,0,1 }, r, sphereCol);
			}

			// --- カプセルコリジョン（橙。両端の円＋4本の稜線） --- //
			const COLOR capCol{ 1.0f, 0.55f, 0.2f, 1.0f };
			for (const auto& cap : kp.impl->GetDebugCapsules())
			{
				const float3 capA = toWorld(cap.a);
				const float3 capB = toWorld(cap.b);
				const float capR = cap.radius * wscale;
				const XMVECTOR a = XMLoadFloat3(&capA);
				const XMVECTOR b = XMLoadFloat3(&capB);
				XMVECTOR axis = XMVectorSubtract(b, a);
				if (XMVectorGetX(XMVector3LengthSq(axis)) < 1e-8f)
					axis = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
				axis = XMVector3Normalize(axis);

				float3 axisF; XMStoreFloat3(&axisF, axis);
				drawCircle(capA, axisF, capR, capCol);
				drawCircle(capB, axisF, capR, capCol);

				XMVECTOR u = XMVector3Cross(axis, XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
				if (XMVectorGetX(XMVector3LengthSq(u)) < 1e-6f)
					u = XMVector3Cross(axis, XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f));
				u = XMVector3Normalize(u);
				const XMVECTOR v = XMVector3Cross(axis, u);

				const XMVECTOR dirs[4] = { u, XMVectorNegate(u), v, XMVectorNegate(v) };
				for (const XMVECTOR& d : dirs)
				{
					float3 s0, s1;
					XMStoreFloat3(&s0, XMVectorAdd(a, XMVectorScale(d, capR)));
					XMStoreFloat3(&s1, XMVectorAdd(b, XMVectorScale(d, capR)));
					m_DebugLineRenderer.AddLine(s0, s1, capCol);
				}
			}
		});
}

void RuntimeScene::DrawLight()
{
	m_World.Each<TransformComponent, LightComponent>(
		[this](Entity entity, TransformComponent& transform, LightComponent& light)
		{
			if (!light.showGizmo)
			{
				return;
			}


			// デバッグlineの色を設定
			COLOR color = { 1.0f,1.0f,1.0f,1.0f };

			// 位置取得
			const POSITION pos = transform.position;

			// 方向を正規化
			vector V = DirectX::XMVector3Normalize(
				DirectX::XMLoadFloat3(&light.direction));
			float3 dir;
			DirectX::XMStoreFloat3(&dir, V);

			const int seg = 24;
			const float pi = 3.14159265f;

			// --------//
			//	 種類別 //
			// --------//
			switch (light.type)
			{
				// --------------------------//
				//		Directional Light	 //
				// --------------------------//
			case LightComponent::LightType::Directional:
			{
				const float4 arrowColor = { 1.0f, 0.9f, 0.2f, 1.0f };  // 黄色で目立たせる
				const float len = 3.0f;
				const float3 tip = pos + float3{ dir.x * len, dir.y * len, dir.z * len };

				// 軸線（光源位置 -> 進行方向）
				m_DebugLines.push_back({ pos, tip, arrowColor });

				// dirに直交する2軸（矢じり用）
				float3 upv = (fabsf(dir.y) > 0.99f) ? float3{ 1,0,0 } : float3{ 0,1,0 };
				vector rV = DirectX::XMVector3Normalize(
					DirectX::XMVector3Cross(V, DirectX::XMLoadFloat3(&upv)));
				vector uV = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(V, rV));
				float3 r, u;
				DirectX::XMStoreFloat3(&r, rV);
				DirectX::XMStoreFloat3(&u, uV);

				// 矢じり（先端から手前へ4本）
				const float head = 0.4f;
				const float3 back = tip - float3{ dir.x * head, dir.y * head, dir.z * head };
				m_DebugLines.push_back({ tip, back + r * head, arrowColor });
				m_DebugLines.push_back({ tip, back - r * head, arrowColor });
				m_DebugLines.push_back({ tip, back + u * head, arrowColor });
				m_DebugLines.push_back({ tip, back - u * head, arrowColor });
				break;
			}
			// ------------------//
			//		Point Light	 //
			// ------------------//
			case LightComponent::LightType::Point:
			{
				const float radius = light.range;
				for (int axis = 0; axis < 3; ++axis)
				{
					for (int i = 0; i < seg; ++i)
					{
						float a0 = (float)i / seg * 2 * pi;
						float a1 = (float)(i + 1) / seg * 2 * pi;
						float3 p1, p2;
						if (axis == 0)
						{
							p1 = pos + float3{ cosf(a0) * radius,sinf(a0) * radius,0.0f };
							p2 = pos + float3{ cosf(a1) * radius,sinf(a1) * radius,0.0f };
						}
						else if (axis == 1)
						{
							p1 = pos + float3{ cosf(a0) * radius,0.0f,sinf(a0) * radius };
							p2 = pos + float3{ cosf(a1) * radius,0.0f,sinf(a1) * radius };
						}
						else
						{
							p1 = pos + float3{ 0.0f,cosf(a0) * radius,sinf(a0) * radius };
							p2 = pos + float3{ 0.0f,cosf(a1) * radius,sinf(a1) * radius };
						}
						m_DebugLines.push_back({ p1,p2,color });
					}
				}
				break;
			}
			// ------------------//
			//		Spot Light	 //
			// ------------------//
			case LightComponent::LightType::Spot:
			{
				const float len = light.range;
				const float half = DirectX::XMConvertToRadians(light.spotAngle * 0.5f);
				const float rEnd = tanf(half) * len;	// 底面半径
				const float3 apex = pos;	// 頂点	
				const float3 center = pos + dir * len;

				// dirに直行する2軸
				float3 up = (fabsf(dir.y) > 0.99f) ? float3{ 1,0,0 } : float3{ 0,1,0 };
				vector rV = DirectX::XMVector3Normalize(
					DirectX::XMVector3Cross(V, DirectX::XMLoadFloat3(&up)));
				vector uV = DirectX::XMVector3Normalize(
					DirectX::XMVector3Cross(V, rV));
				float3 u, r;
				DirectX::XMStoreFloat3(&r, rV);
				DirectX::XMStoreFloat3(&u, uV);

				float3 prev;
				for (int i = 0; i <= seg; ++i)
				{
					float a = (float)i / seg * 2 * pi;
					float3 rim = center + r * (cosf(a) * rEnd) + u * (sinf(a) * rEnd);
					if (i > 0)
						m_DebugLines.push_back({ prev,rim,color });	// 底面
					if (i % (seg / 4) == 0)
						m_DebugLines.push_back({ apex,rim,color });	// 頂点から底面への線
					prev = rim;
				}
			}
				break;
			case LightComponent::LightType::Laser:
			{
				const float len = light.range;
				const float r = 0.02f;	// 太さ
				const float4 laserColor = { 1.0f, 0.15f, 0.15f, 1.0f }; // 目立つ赤系
				const float3 tip = pos + dir * len;

				// 中心の1本
				m_DebugLines.push_back({ pos, tip, laserColor });

				// 太さを表現する細い円柱アウトライン
				float3 up = (fabsf(dir.y) > 0.99f) ? float3{ 1,0,0 } : float3{ 0,1,0 };
				vector rV = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(V, DirectX::XMLoadFloat3(&up)));
				vector uV = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(V, rV));
				float3 r_, u_;
				DirectX::XMStoreFloat3(&r_, rV);
				DirectX::XMStoreFloat3(&u_, uV);

				for (int i = 0; i < 4; ++i)
				{
					float a = (float)i / 4 * 2 * pi;
					float3 offset = r_ * (cosf(a) * r) + u_ * (sinf(a) * r);
					m_DebugLines.push_back({ pos + offset, tip + offset, laserColor });
				}
				break;
			}
			}
		});
}

void RuntimeScene::DrawColliders()
{
	const float4 green = { 0.0f, 1.0f, 0.0f, 1.0f };   // コライダーは緑

	m_World.Each<TransformComponent, ColliderComponent>(
		[&](Entity, TransformComponent& tr, ColliderComponent& col)
		{
			// 回転クォータニオンをロード
			const auto rot = DirectX::XMQuaternionNormalize(
				DirectX::XMLoadFloat4(&tr.rotation));
			const DirectX::XMVECTOR origin = DirectX::XMLoadFloat3(&tr.position);

			// ローカル座標 → ワールド座標に変換するヘルパー
			auto toWorld = [&](float x, float y, float z) -> float3
				{
					DirectX::XMVECTOR p = DirectX::XMVectorSet(x, y, z, 0.0f);
					p = DirectX::XMVector3Rotate(p, rot);
					p = DirectX::XMVectorAdd(p, origin);
					float3 out;
					DirectX::XMStoreFloat3(&out, p);
					return out;
				};

			auto line = [&](float3 a, float3 b)
				{
					m_DebugLineRenderer.AddLine(a, b, green);
				};

			switch (col.shapeType)
			{
			case ColliderComponent::ShapeType::Box:
			{
				const float hx = col.size.x * 0.5f;
				const float hy = col.size.y * 0.5f;
				const float hz = col.size.z * 0.5f;

				// 8頂点
				float3 v[8] = {
					toWorld(-hx, -hy, -hz), toWorld(hx, -hy, -hz),
					toWorld(hx, -hy,  hz), toWorld(-hx, -hy,  hz),
					toWorld(-hx,  hy, -hz), toWorld(hx,  hy, -hz),
					toWorld(hx,  hy,  hz), toWorld(-hx,  hy,  hz),
				};
				// 下面
				line(v[0], v[1]); line(v[1], v[2]); line(v[2], v[3]); line(v[3], v[0]);
				// 上面
				line(v[4], v[5]); line(v[5], v[6]); line(v[6], v[7]); line(v[7], v[4]);
				// 縦
				line(v[0], v[4]); line(v[1], v[5]); line(v[2], v[6]); line(v[3], v[7]);
				break;
			}
			case ColliderComponent::ShapeType::Sphere:
			case ColliderComponent::ShapeType::Mesh:   // Meshは暫定でSphere扱い
			{
				const float r = col.radius;
				constexpr int seg = 24;
				// XY / YZ / XZ の3リング
				for (int i = 0; i < seg; ++i)
				{
					const float a = DirectX::XM_2PI * i / seg;
					const float b = DirectX::XM_2PI * (i + 1) / seg;
					line(toWorld(cosf(a) * r, sinf(a) * r, 0), toWorld(cosf(b) * r, sinf(b) * r, 0));
					line(toWorld(0, cosf(a) * r, sinf(a) * r), toWorld(0, cosf(b) * r, sinf(b) * r));
					line(toWorld(cosf(a) * r, 0, sinf(a) * r), toWorld(cosf(b) * r, 0, sinf(b) * r));
				}
				break;
			}
			case ColliderComponent::ShapeType::Capsule:
			{
				const float r = col.radius;
				const float hh = col.size.y * 0.5f;   // 半分の円柱高さ
				constexpr int seg = 24;

				// 上下の円（Y軸方向のカプセル）
				for (int i = 0; i < seg; ++i)
				{
					const float a = DirectX::XM_2PI * i / seg;
					const float b = DirectX::XM_2PI * (i + 1) / seg;
					line(toWorld(cosf(a) * r, hh, sinf(a) * r), toWorld(cosf(b) * r, hh, sinf(b) * r));
					line(toWorld(cosf(a) * r, -hh, sinf(a) * r), toWorld(cosf(b) * r, -hh, sinf(b) * r));
				}
				// 側面の4本
				line(toWorld(r, -hh, 0), toWorld(r, hh, 0));
				line(toWorld(-r, -hh, 0), toWorld(-r, hh, 0));
				line(toWorld(0, -hh, r), toWorld(0, hh, r));
				line(toWorld(0, -hh, -r), toWorld(0, hh, -r));

				// 上下の半球（縦アーチ）
				for (int i = 0; i < seg / 2; ++i)
				{
					const float a = DirectX::XM_PI * i / (seg / 2);
					const float b = DirectX::XM_PI * (i + 1) / (seg / 2);
					// 上半球
					line(toWorld(cosf(a) * r, hh + sinf(a) * r, 0), toWorld(cosf(b) * r, hh + sinf(b) * r, 0));
					line(toWorld(0, hh + sinf(a) * r, cosf(a) * r), toWorld(0, hh + sinf(b) * r, cosf(b) * r));
					// 下半球
					line(toWorld(cosf(a) * r, -hh - sinf(a) * r, 0), toWorld(cosf(b) * r, -hh - sinf(b) * r, 0));
					line(toWorld(0, -hh - sinf(a) * r, cosf(a) * r), toWorld(0, -hh - sinf(b) * r, cosf(b) * r));
				}
				break;
			}
			}
		});
}

void RuntimeScene::DrawLaserBeams(const RenderContext& context, ID3D12PipelineState* psoOverride, bool emitFirework)
{
	PROFILE_SCOPE("Draw/Beams");
	GPU_PROFILE_SCOPE(context.CommandList, "Draw/Beams");
	// カメラワールド位置をview行列から復元（ビルボード計算用）
	const auto viewMat = DirectX::XMLoadFloat4x4(&context.view);
	DirectX::XMVECTOR det;
	const auto invView = DirectX::XMMatrixInverse(&det, viewMat);
	float3 camPos;
	DirectX::XMStoreFloat3(&camPos, invView.r[3]);

	m_BeamRenderer.Begin();

	constexpr int kColumns = 6; // ビーム断面の分割数（芯のグローを滑らかにするため）

	m_World.Each<TransformComponent, LightComponent, LightBeamComponent>(
		[&](Entity, TransformComponent& tr, LightComponent& light, LightBeamComponent& beam)
		{
			if (!light.isActive || !beam.showBeam)
				return;
			const bool isLaser = (light.type == LightComponent::LightType::Laser);
			const bool isSpotBeam = (light.type == LightComponent::LightType::Spot);
			if (!isLaser && !isSpotBeam)
				return;
			const float3 origin = tr.position;
			const float3 dir = light.direction; // LightSystemで正規化・首振り済み
			const float3 tip = origin + dir * light.range;
			// ビーム軸・カメラ方向に直交する「幅方向」ベクトル(既存のまま)
			DirectX::XMVECTOR dV = DirectX::XMLoadFloat3(&dir);
			DirectX::XMVECTOR toCamV = DirectX::XMVector3Normalize(
				DirectX::XMVectorSubtract(DirectX::XMLoadFloat3(&camPos), DirectX::XMLoadFloat3(&origin)));
			DirectX::XMVECTOR widthV = DirectX::XMVector3Cross(dV, toCamV);
			if (DirectX::XMVectorGetX(DirectX::XMVector3Length(widthV)) < 1e-4f)
			{
				DirectX::XMVECTOR up = (fabsf(dir.y) > 0.99f)
					? DirectX::XMVectorSet(1, 0, 0, 0)
					: DirectX::XMVectorSet(0, 1, 0, 0);
				widthV = DirectX::XMVector3Cross(dV, up);
			}
			widthV = DirectX::XMVector3Normalize(widthV);
			float3 widthAxis;
			DirectX::XMStoreFloat3(&widthAxis, widthV);
			// 半幅: レーザーは一定、スポットは円錐に沿って開く
			const float hwStart = std::max(beam.beamWidth, 0.001f) * 0.5f;
			float hwEnd = hwStart;
			float tipAlpha = 1.0f;
			if (isSpotBeam)
			{
				const float half = DirectX::XMConvertToRadians(light.spotAngle * 0.5f);
				hwEnd = tanf(half) * light.range;   // 円錐の底面半径
				tipAlpha = beam.beamColorEnd.w;    // 先端の残り具合(0で空中に消える)
			}
			const float g = std::max(beam.glowIntensity, 1.0f);
			for (int c = 0; c < kColumns; ++c)
			{
				const float x0 = -1.0f + 2.0f * c / kColumns;
				const float x1 = -1.0f + 2.0f * (c + 1) / kColumns;
				const float core0 = 1.0f - fabsf(x0);
				const float core1 = 1.0f - fabsf(x1);
				const float3 o0 = origin + widthAxis * (x0 * hwStart);
				const float3 o1 = origin + widthAxis * (x1 * hwStart);
				const float3 t0 = tip + widthAxis * (x0 * hwEnd);
				const float3 t1 = tip + widthAxis * (x1 * hwEnd);
				const float4 cO0 = { light.color.x * g, light.color.y * g, light.color.z * g, core0 };
				const float4 cO1 = { light.color.x * g, light.color.y * g, light.color.z * g, core1 };
				const float4 cT0 = { beam.beamColorEnd.x * g, beam.beamColorEnd.y * g, beam.beamColorEnd.z * g, core0 * tipAlpha };
				const float4 cT1 = { beam.beamColorEnd.x * g, beam.beamColorEnd.y * g, beam.beamColorEnd.z * g, core1 * tipAlpha };
				m_BeamRenderer.AddTriangle(o0, cO0, o1, cO1, t1, cT1);
				m_BeamRenderer.AddTriangle(o0, cO0, t1, cT1, t0, cT0);
			}
		});
	m_BeamRenderer.Draw(context, psoOverride);
}

void RuntimeScene::EditorUpdate(float dt)
{
	// エディタでも曲を流してタイムラインを確認できるよう、
	// オーディオ → 曲位置 → タイムライン → ライト の順で回す
	m_AudioSystem.Update(m_World, false);
	m_MusicSyncSystem.Update(m_World, false);

	{ PROFILE_SCOPE("LightSystem"); m_LightSystem.Apply(m_World); }
	m_FreeLookSystem.Update(m_World, dt,CameraComponent::CameraType::Secondary);   // エディタカメラ操作
	m_CameraSystem.Update(m_World, RenderSettings::Get().gameAspect);
	m_Terrain.Update(m_World);
	{ PROFILE_SCOPE("Transform"); m_TransformSystem.Update(m_World); }
	// m_AnimatorSystem.Update(m_World, dt);
}

void RuntimeScene::ApplySkybox()
{
	// 空パスは「エンジン既定の sky.hdr を使う」の意味。
	// スカイボックスを消したいときは Scene 側で m_SkyBox を無効化する
	const std::string& path = GetSkyboxPath();
	const std::wstring resolved = path.empty()
		? EngineAssetPath(L"Texture/sky.hdr").wstring()
		: std::wstring(path.begin(), path.end());

	// スカイボックスの HDR をそのまま IBL の環境マップにも使う
	APP->LoadEnvironment(resolved);

	// 初回はここで生成する(m_CameraIcon と同じ手順)
	if (!m_SkyBox)
	{
		m_SkyBox = std::make_shared<Material>();
		m_SkyBox->Init();
	}

	if (!m_SkyBox->SetTextureFromFile(resolved))
	{
		LOG->LogWarning("RuntimeScene : スカイボックスの読み込みに失敗 "
			+ WideToUtf8(resolved));
		m_SkyBox.reset();
	}
}