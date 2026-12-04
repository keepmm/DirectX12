#pragma once
#include "Material.hpp"
#include "Mesh.hpp"
#include "Defines.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct Glyph
{
	float u0, v0, u1, v1;	// アトラス内UV
	float w, h;				// ピクセルサイズ
	float wofff, yoff;		// べ－スラインからのオフセット
	float xadvance;			// 次の文字までの送り
};

/// @brief 文字の画像を1枚にまとめたもの(フォントアトラス)
/// @note 日本語は字の数が多く、全部を先に焼くと巨大な画像になる。
///       そこでフォントのデータを持っておき、初めて出てきた字だけをその場で焼き足す
class FontAtlas
{
public:
	FontAtlas();
	~FontAtlas();

	bool Build(
		_In_ const std::string& fontPathUtf8
	);

	static constexpr float kRefHeight = 64.0f;

	/// @brief アトラスの一辺(ピクセル)。64px の字で約900字入る。足りなければ 4096 にする
	static constexpr int kAtlasSize = 2048;

	float RefHeight() const { return kRefHeight; }

	/// @brief 文字列に出てくる、まだ焼いていない字を焼く(CPU 側の画像だけ)
	/// @return GPU へ送り直す必要があれば true
	bool EnsureGlyphs(_In_ const std::string& text);

	/// @brief 焼き足した画像を GPU へ送る
	/// @note 中で前のテクスチャを解放する。描画中に呼ぶと壊れるので、先に GPU を待つこと
	void UploadAtlas();

	/// @brief GPU にまだ送っていない字があるか
	bool IsDirty() const;

	/// @brief 文字列の板ポリを作る(UTF-8。'\n' で改行。焼いていない字は飛ばす)
	void BuildTextMesh(
		_Inout_ Mesh& out,
		_In_ const std::string& text,
		_In_ const COLOR& color
	) const;

	/// @brief 文字列の幅と高さ(kRefHeight で描いたときのピクセル)
	float2 Measure(_In_ const std::string& text) const;

	const Glyph* Get(int codepoint) const
	{
		auto it = m_Glyphs.find(codepoint);
		if (it != m_Glyphs.end())
		{
			return &it->second;
		}
		return nullptr;
	}
	inline Material& GetMaterial()
	{
		return m_Material;
	}
	inline float GetLineHeight() const
	{
		return m_LineHeight;
	}
private:
	bool BakeGlyph(int codepoint);

	// stb_truetype の型をヘッダーに出さないため、中身は .cpp 側に置く
	struct Impl;
	std::unique_ptr<Impl> m_Impl;

	std::unordered_map<int, Glyph> m_Glyphs;
	Material m_Material;
	float m_LineHeight = 0;
};

class FontLibrary
{
public:
	static FontAtlas* Get(const std::string& fontPath)
	{
		auto& map = Instance().m_Atlases;
		auto it = map.find(fontPath);
		if (it != map.end()) return it->second.get();

		auto atlas = std::make_unique<FontAtlas>();
		if (!atlas->Build(fontPath)) return nullptr;   // 1回だけ焼く
		FontAtlas* ptr = atlas.get();
		map[fontPath] = std::move(atlas);
		return ptr;
	}

	// デバイス破棄前に呼ぶ（任意・後述）
	static void Clear() { Instance().m_Atlases.clear(); }

private:
	static FontLibrary& Instance() { static FontLibrary i; return i; }
	std::unordered_map<std::string, std::unique_ptr<FontAtlas>> m_Atlases;
};
