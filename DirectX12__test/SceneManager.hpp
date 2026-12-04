/*****************************************************************//**
 * \file   SceneManager.hpp
 * \brief  シーンを管理するクラス
 * 
 * 作成者 keeeeep
 * 作成日 2026/5/22
 * 更新履歴	5.10 作成
 *			5.22 リファクタリング
 * *********************************************************************/
#pragma once

#include "Scene.hpp"
#include "RenderContext.hpp"
#include "Engine/ThreadPool.hpp"
#include "AsyncLoader.hpp"
#include "AssetExt.hpp"

#include <mutex>
#include <unordered_map>
#include <string>
#include <memory>
#include <functional>
#include <filesystem>

enum class TransitionPhase
{
	None,
	FadeOut,
	FadeIn
};

class MenuScene;

class SceneManager
{
public:
	SceneManager();
	~SceneManager() = default;

	using SceneFactory = std::function<std::unique_ptr<Scene>(const std::string& jsonPath)>;

	/// @brief シーン名 → ファイルパス
	/// @note .scene を優先し、無ければ旧形式の .json を返す(既存プロジェクトの互換)。
	///       どちらも無ければ新規保存先として .scene を返す
	static std::string ScenePathFromName(const std::string& name)
	{
		const std::string base = "Assets/Scenes/" + name;
		const std::string scene = base + AssetExt::Scene;
		const std::string legacy = base + AssetExt::LegacyScene;

		std::error_code ec;
		if (!std::filesystem::exists(scene, ec) && std::filesystem::exists(legacy, ec))
			return legacy;
		return scene;
	}

	void SetSceneFactory(SceneFactory factory) { m_SceneFactory = std::move(factory); }

	bool RegisterScene(_In_ const std::string& name);

	/// @brief 未登録なら Assets/Scenes/<name>.json から登録する(遅延登録)
	/// @note  m_SceneMutex を内部で取るので、ロックを持ったまま呼ばないこと
	void EnsureRegistered(_In_ const std::string& name);

	/// @brief シーンの登録
	void RegisterScene(_In_ const std::string& name, _In_ std::unique_ptr<Scene> scene);

	/// @brief シーン追加ロード
	/// @param name 追加ロードするシーンの名前
	void LoadScene(_In_ const std::string& name);

	/// @brief 
	/// @param name 
	void LoadSceneAdditive(_In_ const std::string& name);

	/// @brief 指定シーンをアンロード
	/// @param name 
	void UnloadScene(_In_ const std::string& name);

	/// @brief 終了時にすべてのシーンを壊す
	/// @note 静的変数の破棄に任せると、PhysX の本体(関数内 static)が先に消えていて、
	///       シーンの物理を片付けるところで落ちる。デバイスや PhysX が生きているうちに呼ぶ
	void Shutdown();

	/// @brief 指定名のシーンを取得
	/// @param name 取得するシーン名
	/// @return 指定されたシーンのポインタ
	Scene* GetScene(_In_ const std::string& name)const;

	/// @brief アクティブなシーンを取得
	/// @return アクティブなシーンのポインタ
	Scene* GetActiveScene() const;

	/// @brief シーンの更新処理
	void Update(_In_ float deltatime);
	void FixedUpdate(_In_ float fixedDeltatime);
	void LateUpdate(_In_ float deltatime);
	void UpdateFade(_In_ float deltatime);

	/// @brief シーンの描画処理
	void Draw(_In_ const RenderContext& renderContext);

	/// @brief ThreadPoolの取得
	ThreadPool& GetThreadPool() { return m_ThreadPool; }

	/// @brief フェードインアウト用のシーン切り替え要求
	void RequestSceneChangeWithFade(const std::string& name);

	void RequestSceneChangeWithString(const std::string& name);

	float GetFadeAlpha() const { return m_FadeAlpha; }
private:
	struct SceneEntry
	{
		std::unique_ptr<Scene> scene;
		bool isLoaded = false;
		bool isPending = false;
	};
	std::unordered_map<std::string,SceneEntry> m_Scenes;
	std::vector<Scene*> m_LoadedScenes; // 複数シーンがアクティブな場合に備えてvectorで管理
	Scene* m_ActiveScene = nullptr;
	std::string m_NextSceneName;
	bool m_SceneChangeRequested = false;
	SceneFactory m_SceneFactory;

	std::queue<std::string> m_LoadQueue;
	std::queue<std::string> m_UnloadQueue;

	mutable std::mutex m_SceneMutex;
	ThreadPool m_ThreadPool;

	/// @brief シーンコールバック設定
	void ProcessSceneQueue();
	void SetActiveScene(_In_ const std::string& name);
	void UpdateLoadedScenes(_In_ float deltatime);
	void DrawLoadedScenes(_In_ const RenderContext& renderContext);
	Scene* FindLoadedScene(_In_ const std::string& name) const;

	// 遷移演出
	TransitionPhase m_Transition;
	float m_FadeAlpha = 0.0f;	//0 透明 : 1 真っ黒
	float m_FadeSpeed = 2.0f;	//1秒で 0 -> 1になる 2.0なら0.5秒
	std::string m_PendingSceneName;
	std::string m_PendingScenePath;

	bool m_WasPlaying = false;
};

