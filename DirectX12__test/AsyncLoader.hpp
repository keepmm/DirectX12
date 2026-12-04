/*****************************************************************//**
 * \file   AsyncLoader.hpp
 * \brief  非同期処理のロード
 * 
 * 作成者 keeeep
 * 作成日 2026/6/28
 * 更新履歴	6.28 作成
 * *********************************************************************/
#pragma once

#include "Defines.hpp"
#include "Engine/ThreadPool.hpp"
#include "ModelData.hpp"
#include "ModelLoader.hpp"
#include <chrono>

class AsyncLoader
{
public:
	static AsyncLoader& Get()
	{
		static AsyncLoader s;
		return s;
	}

	// 遅延初期化（Deviceが用意できてから）
	void Init(_In_ ThreadPool* pool, _In_ const ComPtr<ID3D12Device>& device)
	{
		m_Pool = pool;
		m_Device = device;
	}

	bool IsReady() const { return m_Pool != nullptr; }

	// 終了時に明示的に片付ける（静的破棄順の事故防止）
	void Shutdown()
	{
		m_Pending.clear();
		m_Pool = nullptr;
		m_Device.Reset();
	}

	void LoadModelAsync(
		_In_ const std::string& filepath,
		float scale,
		std::function<void(ModelLoadResult)> onDone)
	{
		if (m_Pool == nullptr) return;   // 未初期化ガード

		Pending p;
		p.future = m_Pool->Enqueue([filepath, scale]() {
			return ModelLoader::ParseFile(filepath, scale);
			});
		p.onDone = std::move(onDone);
		m_Pending.push_back(std::move(p));
	}

	void LoadVMDAsync(
		_In_ const std::string& filePath,
		_In_ const Skeleton& skeleton,
		std::function<void(AnimationClip)> onDone
	)
	{
		if (m_Pool == nullptr) return;

		PendingClip p;
		Skeleton skelCopy = skeleton; // スケルトンをコピーしてラムダに渡す
		p.future = m_Pool->Enqueue([filePath, skelCopy]() {
			return ModelLoader::LoadVMDClip(filePath, skelCopy);
			});
		p.onDone = std::move(onDone);
		m_PendingClips.push_back(std::move(p));
	}

	/// @brief モデルファイル(.fbx など)からアニメーションだけ読む
	/// @note VMD と違いスケルトンは要らない。ボーン名で後から突き合わせる
	void LoadAnimationFileAsync(
		_In_ const std::string& filePath,
		std::function<void(std::vector<AnimationClip>)> onDone)
	{
		if (m_Pool == nullptr) return;

		PendingClipList p;
		p.future = m_Pool->Enqueue([filePath]() {
			return ModelLoader::LoadAnimationsOnly(filePath);
			});
		p.onDone = std::move(onDone);
		m_PendingClipLists.push_back(std::move(p));
	}

	void ProcessCompletedTasks()
	{
		// 終わったものを先に取り出してから完了処理を呼ぶ。
		// 完了処理の中で次の読み込みを積む(LoadModelAsync → push_back)ことがあり、
		// 回している最中の vector が伸びると、イテレータが壊れてヒープを壊す
		std::vector<Pending> doneModels = TakeReady(m_Pending);
		for (auto& p : doneModels)
		{
			ModelCpuData cpu = p.future.get();
			ModelLoadResult result = ModelLoader::upload(std::move(cpu));
			if (p.onDone) p.onDone(std::move(result));
		}

		std::vector<PendingClip> doneClips = TakeReady(m_PendingClips);
		for (auto& p : doneClips)
		{
			AnimationClip clip = p.future.get();
			if (p.onDone) p.onDone(std::move(clip));   // メインスレッドで実行
		}

		std::vector<PendingClipList> doneClipLists = TakeReady(m_PendingClipLists);
		for (auto& p : doneClipLists)
		{
			auto clips = p.future.get();
			if (p.onDone) p.onDone(std::move(clips));   // メインスレッドで実行
		}
	}

	size_t PendingCount() const { return m_Pending.size(); }

private:
	AsyncLoader() = default;                       // シングルトン
	AsyncLoader(const AsyncLoader&) = delete;
	AsyncLoader& operator=(const AsyncLoader&) = delete;

	struct Pending
	{
		std::future<ModelCpuData> future;
		std::function<void(ModelLoadResult)> onDone;
	};

	struct PendingClip
	{
		std::future<AnimationClip> future;
		std::function<void(AnimationClip)> onDone;
	};
	std::vector<PendingClip> m_PendingClips;

	struct PendingClipList
	{
		std::future<std::vector<AnimationClip>> future;
		std::function<void(std::vector<AnimationClip>)> onDone;
	};
	std::vector<PendingClipList> m_PendingClipLists;

	ThreadPool* m_Pool = nullptr;                  // 参照→ポインタ（後から差せる）
	ComPtr<ID3D12Device> m_Device;
	std::vector<Pending> m_Pending;

	/// @brief 読み終わったものを list から抜き出す(積んだ順は保つ)
	template<class T>
	static std::vector<T> TakeReady(std::vector<T>& list)
	{
		std::vector<T> ready;
		for (auto it = list.begin(); it != list.end(); )
		{
			if (it->future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			{
				ready.push_back(std::move(*it));
				it = list.erase(it);
			}
			else
			{
				++it;
			}
		}
		return ready;
	}
};