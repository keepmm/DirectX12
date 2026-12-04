#include "SceneManager.hpp"
#include "Logger.hpp"
#include "PlayState.hpp"
#include "RuntimeScene.hpp"
#include "SceneSerializer.hpp"
#include "ModelLoader.hpp"

#include <filesystem>

namespace
{
	/// @brief Assets/Scenes/<name>.scene(または旧形式の .json)が実在するか
	bool SceneJsonExists(const std::string& name)
	{
		std::error_code ec;
		return std::filesystem::exists(SceneManager::ScenePathFromName(name), ec);
	}
}

SceneManager::SceneManager()
	: m_ThreadPool(std::thread::hardware_concurrency())
{
}

void SceneManager::EnsureRegistered(const std::string& name)
{
	{
		std::lock_guard<std::mutex> lk(m_SceneMutex);
		if (m_Scenes.count(name)) return;
	}
	if (!SceneJsonExists(name))
	{
		LOG->LogError("Scene '" + name + "'の JSON が見つかりません: "
			+ ScenePathFromName(name));
		return;
	}
	RegisterScene(name);
	LOG->LogInfo("Scene '" + name + "'を遅延登録しました");
}

bool SceneManager::RegisterScene(const std::string& name)
{
	if(!m_SceneFactory) return false;

	{
		std::lock_guard<std::mutex> lk(m_SceneMutex);
		if (m_Scenes.count(name)) return true;
	}
	RegisterScene(name, m_SceneFactory(ScenePathFromName(name)));
	return true;   // 戻り値が無く未定義動作になっていた(C4715)
}

void SceneManager::RegisterScene(const std::string& name, std::unique_ptr<Scene> scene)
{
	// 非同期処理をロック
	std::unique_lock<std::mutex> lock(m_SceneMutex);
	if (m_Scenes.find(name) != m_Scenes.end())
	{
		LOG->LogWarning("Scene '" + name + "'は既に登録されています");
		return;
	}
	// シーン名を設定して登録
	scene->SetSceneName(name);
	m_Scenes[name].scene = std::move(scene);
	LOG->LogInfo("Scene '" + name + "'を登録しました");
}

void SceneManager::LoadScene(const std::string& name)
{
	// 非同期処理をロック
	//std::unique_lock<std::mutex> lock(m_SceneMutex);

	// 未登録でも JSON があればここで登録する。
	// ゲームビルド版は開始シーンしか登録されないので、スクリプトからの
	// LoadScene("Foo") が「登録されていません」で落ちて遷移しなくなる
	EnsureRegistered(name);

	// シーンが登録されているか確認
	if (m_Scenes.find(name) == m_Scenes.end())
	{
		LOG->LogError("Scene '" + name + "'は登録されていません");
		return;
	}

	// 現在のシーンをアンロード
	if (m_ActiveScene)
	{
		m_UnloadQueue.push(m_ActiveScene->GetSceneName());
	}

	// 新しいシーンのロード
	m_LoadQueue.push(name);
	m_NextSceneName = name;
	m_SceneChangeRequested = true;

	LOG->LogInfo("Scene '" + name + "'のロードが要求されました");
}

void SceneManager::LoadSceneAdditive(const std::string& name)
{
	// ロックの外で登録する(RegisterScene が同じ mutex を取るため)
	EnsureRegistered(name);

	// 非同期処理をロック
	std::unique_lock<std::mutex> lock(m_SceneMutex);

	if(m_Scenes.find(name) == m_Scenes.end())
	{
		LOG->LogError("Scene '" + name + "'は登録されていません");
		return;
	}

	m_LoadQueue.push(name);
	LOG->LogInfo("Scene '" + name + "'の追加ロードが要求されました");
}

void SceneManager::UnloadScene(const std::string& name)
{
	// 非同期処理をロック
	std::unique_lock<std::mutex> lock(m_SceneMutex);
	if(m_Scenes.find(name) == m_Scenes.end())
	{
		LOG->LogError("Scene '" + name + "'は登録されていません");
		return;
	}
	m_UnloadQueue.push(name);
	LOG->LogInfo("Scene '" + name + "'のアンロードが要求されました");
}

void SceneManager::Shutdown()
{
	std::unique_lock<std::mutex> lock(m_SceneMutex);
	for (Scene* scene : m_LoadedScenes)
	{
		if (!scene) continue;
		scene->SetState(SceneState::Unloading);
		scene->OnUnload();
		scene->SetState(SceneState::Unloaded);
	}
	m_LoadedScenes.clear();
	m_ActiveScene = nullptr;
	ModelLoader::ClearSharedModels();

	// ここで Scene(と中の PhysicsWorld)を破棄する
	m_Scenes.clear();
	m_LoadQueue = {};
	m_UnloadQueue = {};
	m_SceneChangeRequested = false;
}

Scene* SceneManager::GetScene(const std::string& name) const
{
	// 非同期処理をロック
	std::unique_lock<std::mutex> lock(m_SceneMutex);
	auto it = m_Scenes.find(name);
	if (it != m_Scenes.end())
	{
		return it->second.scene.get();
	}
	return nullptr;
}

Scene* SceneManager::GetActiveScene() const
{
	// 非同期処理をロック
	std::unique_lock<std::mutex> lock(m_SceneMutex);
	return m_ActiveScene;
}

void SceneManager::Update(float deltatime)
{
	// AsyncLoader を一度だけ初期化（deviceが用意できてから）
	if (!AsyncLoader::Get().IsReady())
	{
		AsyncLoader::Get().Init(&m_ThreadPool, APP->GetDevice());
	}

	// 完了した非同期ロードをメインスレッドで反映
	AsyncLoader::Get().ProcessCompletedTasks();

	// シーンロード / アンロード処理
	ProcessSceneQueue();

	// フェード処理
	UpdateFade(deltatime);

	// ロード済みシーンの更新
	UpdateLoadedScenes(deltatime);
}

void SceneManager::Draw(const RenderContext& renderContext)
{
	if (m_ActiveScene && m_ActiveScene->IsActive())
	{
		m_ActiveScene->Draw(renderContext);
	}
}

void SceneManager::RequestSceneChangeWithFade(const std::string& name)
{
	if (m_Transition != TransitionPhase::None) return;
	m_PendingSceneName = name;
	m_Transition = TransitionPhase::FadeOut;
}

void SceneManager::RequestSceneChangeWithString(const std::string& name)
{
	if (m_Transition != TransitionPhase::None) return;
	m_PendingScenePath = name;
	m_Transition = TransitionPhase::FadeOut;
}

void SceneManager::ProcessSceneQueue()
{
	// アンロード処理
	while (!m_UnloadQueue.empty())
	{
		std::string sceneName = m_UnloadQueue.front();
		m_UnloadQueue.pop();

		Scene* scene = FindLoadedScene(sceneName);
		if (scene)
		{
			scene->SetState(SceneState::Unloading);
			scene->OnUnload();
			scene->SetState(SceneState::Unloaded);

			// 使い回し用のモデルと、読み込み待ちの依頼(消える World を指している)を捨てる
			ModelLoader::ClearSharedModels();

			// ロード済みリストから削除
			auto it = std::find(m_LoadedScenes.begin(), m_LoadedScenes.end(), scene);
			if (it != m_LoadedScenes.end())
			{
				m_LoadedScenes.erase(it);
			}

			if (m_ActiveScene == scene)
			{
				m_ActiveScene = nullptr;
			}

			LOG->LogInfo("Scene '" + sceneName + "'がアンロードされました");
		}
	}

	// ロード処理
	while (!m_LoadQueue.empty())
	{
		std::string sceneName = m_LoadQueue.front();
		m_LoadQueue.pop();

		auto it = m_Scenes.find(sceneName);
		if (it != m_Scenes.end())
		{

			Scene* scene = it->second.scene.get();
			if (scene->GetState() == SceneState::Unloaded)
			{
				scene->SetState(SceneState::Loading);
				scene->OnLoad();
				scene->SetState(SceneState::Active);
				m_LoadedScenes.push_back(scene);
				SetActiveScene(sceneName);
				LOG->LogInfo("Scene '" + sceneName + "'がロードされました");
			}

			if (m_SceneChangeRequested && sceneName == m_NextSceneName)
			{
				SetActiveScene(sceneName);
				m_SceneChangeRequested = false;
			}
			else if (!m_SceneChangeRequested)
			{
				// Additiveロードの場合はアクティブシーンを変更しない
				if (std::find(m_LoadedScenes.begin(), m_LoadedScenes.end(), scene) == m_LoadedScenes.end())
				{
					m_LoadedScenes.push_back(scene);
					scene->SetState(SceneState::Active);
					scene->OnStart();
					LOG->LogInfo("Scene '" + sceneName + "'が追加ロードされました");
				}
			}
		}
	}
}

void SceneManager::SetActiveScene(const std::string& name)
{
	Scene* scene = FindLoadedScene(name);
	if (!scene)
	{
		auto it = m_Scenes.find(name);
		if(it != m_Scenes.end())
		{
			scene = it->second.scene.get();
		}
	}

	if (scene)
	{
		// 現在のアクティブシーンを一時停止
		if (m_ActiveScene && m_ActiveScene != scene)
		{
			m_ActiveScene->SetState(SceneState::Paused);
			m_ActiveScene->OnPause();
			LOG->LogInfo("Scene '" + m_ActiveScene->GetSceneName() + "'が一時停止されました");
		}

		// 新しいシーンをアクティブにする
		if(std::find(m_LoadedScenes.begin(),m_LoadedScenes.end(),scene) == m_LoadedScenes.end())
		{
			m_LoadedScenes.push_back(scene);
		}

		m_ActiveScene = scene;
		m_ActiveScene->SetState(SceneState::Active);
		m_ActiveScene->OnStart();
		m_ActiveScene->EnsurePhysicsWorld();

		LOG->LogInfo("Scene '" + name + "'がアクティブになりました");
	}
}

void SceneManager::UpdateLoadedScenes(float deltatime)
{
	for (auto scene : m_LoadedScenes)
	{
		if(scene && scene->IsActive())
		{
			if (PLAY.isPlaying())
			{
				scene->Update(deltatime);
			}
			else if (PLAY.GetCurrentMode() == EngineMode::PAUSE)
			{
				// ポーズ中は UI とメニュー用スクリプトだけを回す
				static_cast<RuntimeScene*>(scene)->PauseUpdate(deltatime);
			}
			else
			{
				static_cast<RuntimeScene*>(scene)->EditorUpdate(deltatime);
			}
		}
	}
}

void SceneManager::DrawLoadedScenes(const RenderContext& renderContext)
{
	if (m_ActiveScene)
	{
		m_ActiveScene->Draw(renderContext);
	}
}

Scene* SceneManager::FindLoadedScene(const std::string& name) const
{
	for(auto scene : m_LoadedScenes)
	{
		if(scene && scene->GetSceneName() == name)
		{
			return scene;
		}
	}
	return nullptr;
}

void SceneManager::FixedUpdate(float fixedDeltatime)
{
	if(!PLAY.isPlaying())
	{
		m_WasPlaying = false;
		return;
	}

	// Play を始めた瞬間: エディタで動かした配置から物理を始めるため、アクターを作り直す
	const bool justStarted = !m_WasPlaying;
	m_WasPlaying = true;

	for (auto scene : m_LoadedScenes)
	{
		if(scene && scene->IsActive())
		{
			PhysicsWorld& physicsWorld = scene->EnsurePhysicsWorld();
			World& world = scene->GetWorld();

			if (justStarted) physicsWorld.RemoveAll();

			physicsWorld.SyncFromWorld(world);     // コンポーネント → アクター
			physicsWorld.Update(fixedDeltatime);
			physicsWorld.MoveCharacters(world, fixedDeltatime);  // キャラクター → Transform
			physicsWorld.SyncTransforms(world);    // アクター → Transform
			physicsWorld.DispatchEvents(world);

			scene->FixedUpdate(fixedDeltatime);
		}
	}
}

void SceneManager::LateUpdate(float deltatime)
{
	for (auto scene : m_LoadedScenes)
	{
		if(scene && scene->IsActive())
		{
			scene->LateUpdate(deltatime);
		}
	}

	// Game フェーズの締め。描画対象と揃えるためアクティブシーンだけが積む
	if (m_ActiveScene)
	{
		static_cast<RuntimeScene*>(m_ActiveScene)->PublishFrameObjects();
	}
}

void SceneManager::UpdateFade(float deltatime)
{
	switch (m_Transition)
	{
	case TransitionPhase::FadeOut:
		m_FadeAlpha += m_FadeSpeed * deltatime;
		if (m_FadeAlpha >= 1.0f)
		{
			m_FadeAlpha = 1.0f;

			// 真っ黒の瞬間に実処理（どちらの遷移かで分岐）
			if (!m_PendingScenePath.empty())
			{
				// 方式A: アクティブシーンにファイルから上書きロード
				if (m_ActiveScene)
				{
					APP->WaitForGPUIdle();
					if (!SceneSerializer::Load(*m_ActiveScene, m_PendingScenePath))
					{
						LOG->LogError("シーンの読み込みに失敗しました: " + m_PendingScenePath);
					}
					// 空のシーンでもカメラとライトは要る。
					// この経路は OnLoad を通らないので、ここで明示的に面倒を見る
					static_cast<RuntimeScene*>(m_ActiveScene)->EnsureEssentials();
				}
				m_PendingScenePath.clear();
			}
			else if (!m_PendingSceneName.empty())
			{
				// 名前指定の切り替え。
				// 旧シーンのメッシュ/テクスチャをGPUが使い終わる前に解放すると
				// デバイスロスト(DRED PageFault)になるので、必ず待ってから捨てる
				APP->WaitForGPUIdle();
				LoadScene(m_PendingSceneName);
				m_PendingSceneName.clear();
			}

			m_Transition = TransitionPhase::FadeIn;
		}
		break;
	case TransitionPhase::FadeIn:
		m_FadeAlpha -= m_FadeSpeed * deltatime;
		if (m_FadeAlpha <= 0.0f)
		{
			m_FadeAlpha = 0.0f;
			m_Transition = TransitionPhase::None;
		}
		break;
	case TransitionPhase::None:
		break;
	default:
		break;
	}
}
