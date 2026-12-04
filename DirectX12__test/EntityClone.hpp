/*****************************************************************//**
 * \file   EntityClone.hpp
 * \brief  シーンに置いた Entity を子ごと複製する(プロジェクトのプレハブ代わり)
 *
 * PrefabLibrary は C++ で登録したプレハブしか出せないので、
 * エディタで作ったものを実行中に増やすには、置いてある物をお手本にして写す。
 *
 * 作成者 keepm
 * 作成日 2026/10/18
 * 更新履歴	10/18 作成
 * *********************************************************************/
#pragma once
#include "World.hpp"

namespace EntityClone
{
	/// @brief Entity を子ごと複製する
	/// @param world 複製先の World
	/// @param source お手本の Entity
	/// @param newParent 複製した物の親(INVALID_ENTITY ならお手本と同じ親)
	/// @return 複製した Entity。失敗したら INVALID_ENTITY
	/// @note メッシュとマテリアルは shared_ptr を写すので、GPU の資源は共有になる。
	///       ScriptComponent だけは、更新中のスクリプト一覧を壊さないよう FlushPending でまとめて付ける
	Entity Clone(World& world, Entity source, Entity newParent = INVALID_ENTITY);

	/// @brief 予約しておいたスクリプトを付ける
	/// @note スクリプトの更新が終わったあと(RuntimeScene::LateUpdate)に呼ぶ
	void FlushPending(World& world);
}
