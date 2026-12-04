#include "Application.hpp"
#include "RuntimeScene.hpp"
#include "Polygon.hpp"
#include "Logger.hpp"
#include "PrefabLibrary.hpp"
#include "Components.hpp"
#include "ModelLoader.hpp"
#include "PlayState.hpp"
#include "ScriptHost.hpp"
#include "AudioEngine.hpp"
#include "FontAtlas.hpp"
#include "MaterialPreview.hpp"
#include "ThumbnailCache.hpp"

Application::Application()
{
}

Application* Application::GetInstance()
{
	static Application instance;
	return &instance;
}

HRESULT Application::OnInit()
{
	// ---- 各ウィンドウの初期化 ---- //
	if (IsGameMode())
	{
		PLAY.SetMode(EngineMode::Play);
	}
	else
	{
		m_EditorWindow = std::make_unique<EditorWindow>(*m_DirectX,m_SceneManager);
	}

	MaterialPreview::Get().Init(256);

	// シーンの生成方法を登録(名前→ Assets/Scenes/<名前>.json)
	m_SceneManager.SetSceneFactory([this](const std::string& jsonPath)
		{
			return MakeUnique<RuntimeScene>(jsonPath,
				m_DirectX->GetDevice(),
				m_DirectX->GetLinePso());
		});

	// 開始シーンを登録してロード
	m_SceneManager.RegisterScene(m_StartScene);
	m_SceneManager.LoadScene(m_StartScene);

	// プレハブの初期化
	OnInitPrefabs();

	// ポリゴン初期化
	Polygon::Init(
		m_DirectX->GetDevice(),
		m_DirectX->GetCommandList(),
		m_DirectX->GetPipelineState(E_VERTEX_SHADER::BASIC, E_PIXEL_SHADER::BASIC),
		m_DirectX->GetPipelineStateWireFrame());
	Polygon::CreatePolygon();

	// スクリプトホストの初期化
	// シーン遷移の橋渡し先を先に渡す
	ScriptHost::SetSceneManager(&m_SceneManager);

	ScriptHost::Open(&m_SceneManager.GetActiveScene()->GetWorld());

	// オーディオエンジンの初期化
	AudioEngine::Get().Init();

	return S_OK;
}

void Application::OnUpdate()
{
	if(m_EditorWindow)
	{
		m_EditorWindow->Draw(m_SceneManager);
	}
}

void Application::OnShutDown()
{
	AsyncLoader::Get().Shutdown();
	// シーンは音の Voice を持っているので、AudioEngine より先に壊す
	m_SceneManager.Shutdown();
	AudioEngine::Get().Shutdown();

	FontLibrary::Clear();

	if (m_EditorWindow)
	{
		m_EditorWindow->ReleaseRenderTextures();
	}
	ThumbnailCache::Get().Release();
	MaterialPreview::Get().Release();
}

void Application::OnInitPrefabs()
{
	auto sharedBoxMesh = MakeShared<Mesh>();
	sharedBoxMesh->CreateCube(m_DirectX->GetDevice());

	auto sharedBoxMaterial = MakeShared<Material>();
	// Init が既定のチェッカーテクスチャを作る。
	// ここで特定のアセットを読みに行くと、持っていないプロジェクトでエラーになる
	sharedBoxMaterial->Init();

	PrefabLibrary::Get().RegisterPrefab("Box",
		[sharedBoxMesh, sharedBoxMaterial](Scene& scene, World& world, Entity entity)
		{
			TransformComponent transform{};
			transform.position = float3(0.0f, 0.0f, 0.0f);
			transform.rotation = float4(0.0f, 0.0f, 0.0f, 1.0f);
			transform.scale = float3(1.0f, 1.0f, 1.0f);
			transform.RebuildWorld();

			world.AddComponent<TransformComponent>(entity, transform);
			world.AddComponent<MeshComponent>(entity, MeshComponent{ sharedBoxMesh });
			world.AddComponent<MaterialComponent>(entity, MaterialComponent{ sharedBoxMaterial });

			RigidBodyComponent rb{};
			ColliderComponent collider{};
			collider.shapeType = ColliderComponent::ShapeType::Box;
			collider.size = float3(1.0f, 1.0f, 1.0f);

			world.AddComponent<RigidBodyComponent>(entity, rb);
			world.AddComponent<ColliderComponent>(entity, collider);

			// 物理のアクターは PhysicsWorld::SyncFromWorld が自動で作る
		});

	// プロジェクトが持っていない場合は読みに行かない(assimp がエラーを吐くため)
	ModelLoadResult modelData{};
	if (std::filesystem::exists("Assets/Player.fbx"))
	{
		modelData = ModelLoader::LoadFromFile(m_DirectX->GetDevice(), "Assets/Player.fbx", 0.01f);
	}

	auto modelMesh = modelData.mesh;
	if (modelMesh == nullptr)
	{
		modelMesh = sharedBoxMesh;
	}

	auto modelMaterial = MakeShared<Material>();
	modelMaterial->Init();

	if (!modelData.diffusetextureData.empty())
	{
		modelMaterial->SetTextureFromMemory(modelData.diffusetextureData.data(), modelData.diffusetextureData.size());
	}
	else if (!modelData.diffuseTexturePath.empty())
	{
		modelMaterial->SetTextureFromFile(modelData.diffuseTexturePath);
	}
	// テクスチャが無いときは Init の既定(チェッカー)のまま

	PrefabLibrary::Get().RegisterPrefab("PlayerModel",
		[modelMesh, modelMaterial](Scene&, World& world, Entity entity)
		{
			TransformComponent transform{};
			transform.position = float3(0.0f, 0.0f, 0.0f);
			transform.rotation = float4(0.0f, 0.0f, 0.0f, 1.0f);
			transform.scale = float3(1.0f, 1.0f, 1.0f);
			transform.RebuildWorld();

			world.AddComponent<TransformComponent>(entity, transform);
			world.AddComponent<MeshComponent>(entity, MeshComponent{ modelMesh });
			world.AddComponent<MaterialComponent>(entity, MaterialComponent{ modelMaterial });
		});

	// RigidBodyを持たないBox
	PrefabLibrary::Get().RegisterPrefab("StaticBox",
		[sharedBoxMesh, sharedBoxMaterial](Scene& scene, World& world, Entity entity)
		{
			TransformComponent transform{};
			transform.position = float3(0.0f, 0.0f, 0.0f);
			transform.rotation = float4(0.0f, 0.0f, 0.0f, 1.0f);
			transform.scale = float3(1.0f, 1.0f, 1.0f);
			transform.RebuildWorld();
			world.AddComponent<TransformComponent>(entity, transform);
			world.AddComponent<MeshComponent>(entity, MeshComponent{ sharedBoxMesh });
			world.AddComponent<MaterialComponent>(entity, MaterialComponent{ sharedBoxMaterial });
		});
}

/*
*	@brief 描画に必要な情報をRenderContextにセットする
*/
void Application::ConfigureContext(RenderContext& renderContext)
{
	// --------------------------------------//
	// エディターウィンドウが存在しない場合
	// 情報をセットせず戻る
	// --------------------------------------//
	if (!m_EditorWindow)
	{
		renderContext.viewportRenderTexture = nullptr;
		renderContext.viewport = nullptr;
		renderContext.scissorRect = nullptr;
		return;
	}

	MaterialPreview::Get().RenderRequested(
		m_DirectX->GetCommandList().Get(),renderContext.frameIndex
	);

	// アセットブラウザのサムネイル(描画待ちがあれば 1 枚だけ)
	ThumbnailCache::Get().Render(m_DirectX->GetCommandList().Get(), renderContext.frameIndex);

	auto* editortex = m_EditorWindow->GetEditorRenderTexture();

	// ===== パス1: Scene View（先に描画）=====
	auto* editorTex = m_EditorWindow->GetEditorRenderTexture();
	if (editorTex && editorTex->IsValid() && m_EditorWindow->IsEditorViewVisible())
	{
		RenderContext sceneCtx = renderContext;
		m_EditorViewport = editorTex->GetViewport();
		m_EditorScissorRect = editorTex->GetScissorRect();

		sceneCtx.viewportRenderTexture = editorTex;
		sceneCtx.viewport = &m_EditorViewport;
		sceneCtx.scissorRect = &m_EditorScissorRect;
		sceneCtx.isSceneView = true;
		sceneCtx.depthStencilView = m_DirectX->GetDsvHandle();

		m_SceneManager.Draw(sceneCtx);
	}

	// ===== パス2: Game View（呼び出し元で描画される）=====
	auto* gameTex = m_EditorWindow->GetGameRenderTexture();
	if (!gameTex)
	{
		renderContext.viewportRenderTexture = nullptr;
		renderContext.viewport = nullptr;
		renderContext.scissorRect = nullptr;
		return;
	}

	m_GameViewport = gameTex->GetViewport();
		m_GameScissorRect = gameTex->GetScissorRect();

	renderContext.viewportRenderTexture = gameTex;
		renderContext.viewport = &m_GameViewport;
	renderContext.scissorRect = &m_GameScissorRect;
	renderContext.isSceneView = false;
	renderContext.depthStencilView = m_DirectX->GetDsvHandle();

	// タブで隠れている間はゲーム画面も描かない(シャドウ含め1画面ぶん丸ごと浮く)
	renderContext.drawScene = m_EditorWindow->IsGameViewVisible();
}

void Application::ConfigureContext(RenderContext& renderContext, RenderTexture& renderTexture, D3D12_VIEWPORT& viewport, D3D12_RECT& scissorRect, bool isSceneView)
{
	// --------------------------------------//
// エディターウィンドウが存在しない場合
// 情報をセットせず戻る
// --------------------------------------//
	if (!m_EditorWindow)
	{
		renderContext.viewportRenderTexture = nullptr;
		renderContext.viewport = nullptr;
		renderContext.scissorRect = nullptr;
		return;
	}

	viewport = renderTexture.GetViewport();
	scissorRect = renderTexture.GetScissorRect();

	renderContext.viewportRenderTexture = &renderTexture;
	renderContext.viewport = &viewport;
	renderContext.scissorRect = &scissorRect;
	renderContext.isSceneView = isSceneView;
}
