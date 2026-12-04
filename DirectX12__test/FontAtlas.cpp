// FontAtlas.cpp の先頭で1回だけ
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"
#include "FontAtlas.hpp"
#include "Util.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

#define NOMINMAX
#undef min
#undef max

struct FontAtlas::Impl
{
	// stbtt_fontinfo はこの中を指し続けるので、Build のあとも捨てない
	std::vector<unsigned char> ttf;
	stbtt_fontinfo font{};
	float scale = 1.0f;

	// kAtlasSize x kAtlasSize の濃淡。焼き足しのたびに GPU 用の RGBA へ変換して送る
	std::vector<unsigned char> gray;
	int penX = 1, penY = 1, rowH = 0;

	// GPU にまだ送っていない字がある
	bool dirty = false;
};

namespace
{
	/// @brief UTF-8 から1文字(コードポイント)取り出して i を進める
	/// @note 先頭バイトの上位ビットで長さが決まる(0xxxxxxx:1 110xxxxx:2 1110xxxx:3 11110xxx:4)。
	///       続きのバイトは 10xxxxxx で、下位6ビットずつ足していく。壊れた並びは '?' にする
	int NextCodepoint(const std::string& s, size_t& i)
	{
		const unsigned char c = static_cast<unsigned char>(s[i]);
		auto cont = [&](size_t k) { return static_cast<int>(static_cast<unsigned char>(s[i + k]) & 0x3F); };

		int cp = '?';
		size_t n = 1;
		if (c < 0x80) { cp = c; }
		else if ((c >> 5) == 0x6 && i + 1 < s.size()) { cp = ((c & 0x1F) << 6) | cont(1); n = 2; }
		else if ((c >> 4) == 0xE && i + 2 < s.size()) { cp = ((c & 0x0F) << 12) | (cont(1) << 6) | cont(2); n = 3; }
		else if ((c >> 3) == 0x1E && i + 3 < s.size()) { cp = ((c & 0x07) << 18) | (cont(1) << 12) | (cont(2) << 6) | cont(3); n = 4; }
		i += n;
		return cp;
	}
}

FontAtlas::FontAtlas() : m_Impl(std::make_unique<Impl>()) {}

// Impl は .cpp でしか中身が見えないので、unique_ptr の破棄もここで行う
FontAtlas::~FontAtlas() = default;

bool FontAtlas::Build(const std::string& fontPathUtf8)
{
	// フォントファイル読み込み
	std::ifstream f(Utf8ToWide(fontPathUtf8), std::ios::binary);
	if (!f) return false;

	Impl& s = *m_Impl;
	s.ttf.assign(std::istreambuf_iterator<char>(f), {});

	// .ttc は複数のフォントが入っている。0番(メイリオなら通常体)を使う
	if (!stbtt_InitFont(&s.font, s.ttf.data(), stbtt_GetFontOffsetForIndex(s.ttf.data(), 0)))
	{
		return false;
	}
	s.scale = stbtt_ScaleForPixelHeight(&s.font, kRefHeight);

	int ascent, descent, lineGap;
	stbtt_GetFontVMetrics(&s.font, &ascent, &descent, &lineGap);
	m_LineHeight = (ascent - descent + lineGap) * s.scale;

	s.gray.assign(static_cast<size_t>(kAtlasSize) * kAtlasSize, 0);
	s.penX = 1;
	s.penY = 1;
	s.rowH = 0;

	// よく使う ASCII は先に焼いておく
	for (int c = 32; c < 127; ++c) BakeGlyph(c);
	UploadAtlas();
	return true;
}

bool FontAtlas::BakeGlyph(int codepoint)
{
	if (m_Glyphs.count(codepoint)) return true;
	Impl& s = *m_Impl;

	// 0 は「このフォントに無い字」。空白は形が無いだけなので焼く
	const int index = stbtt_FindGlyphIndex(&s.font, codepoint);
	if (index == 0 && codepoint != ' ')
	{
		// '?' で代用する。登録しておかないと、出てくるたびに探し直すことになる
		auto q = m_Glyphs.find('?');
		if (q != m_Glyphs.end()) m_Glyphs[codepoint] = q->second;
		return false;
	}

	int w = 0, h = 0, xo = 0, yo = 0;
	unsigned char* bmp = stbtt_GetGlyphBitmap(&s.font, 0, s.scale, index, &w, &h, &xo, &yo);

	// 横に詰めていき、はみ出したら次の段へ
	if (s.penX + w + 1 >= kAtlasSize)
	{
		s.penX = 1;
		s.penY += s.rowH + 1;
		s.rowH = 0;
	}
	if (s.penY + h + 1 >= kAtlasSize)
	{
		// 満杯。kAtlasSize を上げるか kRefHeight を下げる
		if (bmp) stbtt_FreeBitmap(bmp, nullptr);
		return false;
	}

	for (int y = 0; y < h; ++y)
	{
		std::memcpy(&s.gray[static_cast<size_t>(s.penY + y) * kAtlasSize + s.penX],
			bmp + static_cast<size_t>(y) * w, static_cast<size_t>(w));
	}

	int adv, lsb;
	stbtt_GetGlyphHMetrics(&s.font, index, &adv, &lsb);

	Glyph g;
	g.u0 = static_cast<float>(s.penX) / kAtlasSize;
	g.v0 = static_cast<float>(s.penY) / kAtlasSize;
	g.u1 = static_cast<float>(s.penX + w) / kAtlasSize;
	g.v1 = static_cast<float>(s.penY + h) / kAtlasSize;
	g.w = static_cast<float>(w);
	g.h = static_cast<float>(h);
	g.wofff = static_cast<float>(xo);
	g.yoff = static_cast<float>(yo);
	g.xadvance = adv * s.scale;
	m_Glyphs[codepoint] = g;

	// 隣の字と1px あける。くっつけるとバイリニアで隣の字がにじむ
	s.penX += w + 1;
	s.rowH = std::max(s.rowH, h);
	if (bmp) stbtt_FreeBitmap(bmp, nullptr);

	s.dirty = true;
	return true;
}

bool FontAtlas::EnsureGlyphs(const std::string& text)
{
	for (size_t i = 0; i < text.size();)
	{
		const int cp = NextCodepoint(text, i);
		if (cp >= 32 && !m_Glyphs.count(cp)) BakeGlyph(cp);
	}
	return m_Impl->dirty;
}

bool FontAtlas::IsDirty() const
{
	return m_Impl->dirty;
}

void FontAtlas::UploadAtlas()
{
	Impl& s = *m_Impl;

	// R8 -> RGBA8。色は頂点カラーで付けるので白にして、濃淡はアルファへ
	std::vector<std::uint8_t> rgba(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4);
	for (size_t i = 0; i < s.gray.size(); ++i)
	{
		rgba[i * 4 + 0] = 255;
		rgba[i * 4 + 1] = 255;
		rgba[i * 4 + 2] = 255;
		rgba[i * 4 + 3] = s.gray[i];
	}
	m_Material.CreateTextureFromRGBA(kAtlasSize, kAtlasSize, rgba.data());
	s.dirty = false;
}

void FontAtlas::BuildTextMesh(Mesh& out, const std::string& text, const COLOR& color) const
{
	std::vector<Vertex> vb;
	std::vector<std::uint32_t> ib;
	const float baseline = m_LineHeight * 0.8f;
	float penX = 0.0f;
	float penY = 0.0f;

	for (size_t i = 0; i < text.size();)
	{
		const int cp = NextCodepoint(text, i);
		if (cp == '\n')
		{
			penX = 0.0f;
			penY += m_LineHeight;
			continue;
		}

		auto it = m_Glyphs.find(cp);
		if (it == m_Glyphs.end()) continue;
		const Glyph& g = it->second;

		const float x0 = penX + g.wofff;
		const float y0 = penY + baseline + g.yoff;
		const float x1 = x0 + g.w;
		const float y1 = y0 + g.h;
		std::uint32_t base = (std::uint32_t)vb.size();

		vb.push_back({ {x0,y0,0},{0,0,-1}, color, {g.u0,g.v0} });
		vb.push_back({ {x1,y0,0},{0,0,-1}, color, {g.u1,g.v0} });
		vb.push_back({ {x0,y1,0},{0,0,-1}, color, {g.u0,g.v1} });
		vb.push_back({ {x1,y1,0},{0,0,-1}, color, {g.u1,g.v1} });
		ib.insert(ib.end(), { base + 0, base + 1, base + 2, base + 1, base + 3, base + 2 });

		penX += g.xadvance;
	}

	// 空文字のときも作り直す。何もせず戻ると、前の文字がそのまま残って見える
	if (vb.empty())
	{
		for (int k = 0; k < 4; ++k) vb.push_back({ {0,0,0},{0,0,-1}, color, {0,0} });
		ib = { 0, 1, 2, 1, 3, 2 };
	}
	out.Init(APP->GetDevice(), vb, ib);
}

float2 FontAtlas::Measure(const std::string& text) const
{
	float lineW = 0.0f;
	float maxW = 0.0f;
	int lines = 1;
	for (size_t i = 0; i < text.size();)
	{
		const int cp = NextCodepoint(text, i);
		if (cp == '\n')
		{
			maxW = std::max(maxW, lineW);
			lineW = 0.0f;
			++lines;
			continue;
		}
		if (const Glyph* g = Get(cp)) lineW += g->xadvance;
	}
	return float2{ std::max(maxW, lineW), m_LineHeight * lines };
}
