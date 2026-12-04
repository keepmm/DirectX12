// ---- include ---- //
#include "ModelLoader.hpp"
#include "assimp/Importer.hpp"
#include "assimp/postprocess.h"
#include "assimp/scene.h"
#include "Logger.hpp"
#include "Mesh.hpp"
#include <cstdlib>
#include <filesystem>
#include "DirectX.hpp"
#include "assimp/material.h"
#include <DirectXTex.h>
#include "PMXLoader.hpp"
#include "Util.hpp"
#include "Scene.hpp"
#include "AsyncLoader.hpp"
#include "Components.hpp"
#include "MmdPhysics.hpp"
#include "MaterialLibrary.hpp"
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace
{
    // / aiMatrix4x4をfloat4x4に変換
    float4x4 ToFloat4x4(const aiMatrix4x4& mat)
    {
        return float4x4{
            mat.a1,mat.b1,mat.c1,mat.d1,
            mat.a2,mat.b2,mat.c2,mat.d2,
            mat.a3,mat.b3,mat.c3,mat.d3,
            mat.a4,mat.b4,mat.c4,mat.d4,
        };
    }

    /** 
     *  スケルトンノードを追加
     * @param node 
     * @param index 
     * @param skeleton  
     */
    int AddSkeletonNode(const aiNode* node, int parentIndex, Skeleton& skeleton)
    {
        // ノードの取得
        const int index = static_cast<int>(skeleton.nodes.size());

        // ボーンノードの追加
        BoneNode bone{};
        bone.name = node->mName.C_Str();
        if (bone.name.empty())
        {
            bone.name = "node_" + std::to_string(index);
        }
        // 親ノードのインデックスとローカル変換行列を設定
        bone.parentIndex = parentIndex;
        bone.localTransform = ToFloat4x4(node->mTransformation);

        // 子ノードの追加
        skeleton.nodes.push_back(bone);
        skeleton.nameToIndex[bone.name] = index;

        // 子ノードを再帰的に追加
        for (UINT i = 0; i < node->mNumChildren; ++i)
        {
            const int childindex = AddSkeletonNode(node->mChildren[i], index, skeleton);
            skeleton.nodes[index].children.push_back(childindex);
        }

        return index;
    }

    /** 
    *   ボーンの追加 or 既存のボーンのインデックスを取得
     *   @param bone 追加するボーンの情報
     *   @param skinData スキニングデータ
     *   @return 追加したボーンのインデックス、もしくは既存のボーンのインデックス
	 *
    */
    std::uint16_t GetOrAddBoneIndex(const aiBone* bone, SkinData& skinData)
    {
		// ボーン名からインデックスを取得
        const std::string name = bone->mName.C_Str();

		// 既に存在するボーンかどうかを確認
		auto it = skinData.boneNametoIndex.find(name);

        // 見つかった場合そのインデックスを返す
        if (it != skinData.boneNametoIndex.end())
        {
            return it->second;  
        }

		// 新しいボーンを追加
		const std::uint16_t index = static_cast<std::uint16_t>(skinData.boneNames.size());

		// ボーン名とオフセット行列を保存
        skinData.boneNames.push_back(name);
		skinData.offsetMatrices.push_back(ToFloat4x4(bone->mOffsetMatrix));
        skinData.boneNametoIndex.emplace(name, index);
        return index;
    }

    void AddInfluence(BoneInfuence& influence, std::uint16_t boneIndex, float weight)
    {
		// 影響度が0のスロットを探す
        int emptySlot = -1;
        int minSlot = 0;
        float minWeight = influence.weights[0];

		// 空きスロットを探すと同時に、最も影響度の小さいスロットも探す
        for (int i = 0; i < 4; ++i)
        {
            if (influence.weights[i] == 0.0f && emptySlot == -1)
            {
                emptySlot = i;
            }
            if (influence.weights[i] < minWeight)
            {
                minWeight = influence.weights[i];
				minSlot = i;
            }
        }

        const int slot = (emptySlot != -1) ? emptySlot : (weight > minWeight ? minSlot : -1);

        if (slot == -1)
        {
            return;
        }

		// スロットにボーンの影響を追加
        influence.indices[slot] = boneIndex;
		influence.weights[slot] = weight;
    }

    void NormalizeInfluence(std::vector<BoneInfuence>& influence)
    {
        for (auto& influence : influence)
        {
            const float sum = 
				influence.weights[0] + 
                influence.weights[1] + 
                influence.weights[2] + 
                influence.weights[3];

			// 0で割るのを防ぐため、合計が0以下の場合は正規化をスキップ
            if (sum <= 0.0f)
            {
                continue;
            }

            for (float& w : influence.weights)
            {
                w /= sum;
            }
        }
    }

    // ---- アニメーションのキー ---- //
    // assimp のチャンネルは、位置・回転・拡大縮小のキーの数と時刻がそれぞれ別。
    // 位置のキーの数で回すと、位置が1つ・回転が30個のようなチャンネルで回転がほぼ全部捨てられる。
    // 3つの時刻を全部集めて、それぞれの時刻で3つとも補間し直す

    template<class TKey>
    unsigned int FindKey(const TKey* keys, unsigned int count, double t)
    {
        unsigned int k = 0;
        while (k + 1 < count && keys[k + 1].mTime <= t) ++k;
        return k;
    }

    aiVector3D SampleVector(const aiVectorKey* keys, unsigned int count, double t, const aiVector3D& fallback)
    {
        if (count == 0) return fallback;
        const unsigned int k = FindKey(keys, count, t);
        if (k + 1 >= count || t <= keys[k].mTime) return keys[k].mValue;
        const double span = keys[k + 1].mTime - keys[k].mTime;
        const float f = span > 1e-9 ? static_cast<float>((t - keys[k].mTime) / span) : 0.0f;
        return keys[k].mValue + (keys[k + 1].mValue - keys[k].mValue) * f;
    }

    aiQuaternion SampleQuat(const aiQuatKey* keys, unsigned int count, double t)
    {
        if (count == 0) return aiQuaternion();
        const unsigned int k = FindKey(keys, count, t);
        if (k + 1 >= count || t <= keys[k].mTime) return keys[k].mValue;
        const double span = keys[k + 1].mTime - keys[k].mTime;
        const float f = span > 1e-9 ? static_cast<float>((t - keys[k].mTime) / span) : 0.0f;
        aiQuaternion out;
        aiQuaternion::Interpolate(out, keys[k].mValue, keys[k + 1].mValue, f);
        return out.Normalize();
    }

    BoneAnimationChannel BuildChannel(const aiNodeAnim* ch, float tickPerSecond)
    {
        BoneAnimationChannel channel;
        channel.boneName = ch->mNodeName.C_Str();

        std::vector<double> times;
        times.reserve(ch->mNumPositionKeys + ch->mNumRotationKeys + ch->mNumScalingKeys);
        for (unsigned int k = 0; k < ch->mNumPositionKeys; ++k) times.push_back(ch->mPositionKeys[k].mTime);
        for (unsigned int k = 0; k < ch->mNumRotationKeys; ++k) times.push_back(ch->mRotationKeys[k].mTime);
        for (unsigned int k = 0; k < ch->mNumScalingKeys; ++k)  times.push_back(ch->mScalingKeys[k].mTime);
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end(),
            [](double a, double b) { return std::abs(a - b) < 1e-6; }), times.end());

        for (double t : times)
        {
            KeyFrame kf;
            kf.time = static_cast<float>(t / tickPerSecond);
            const aiVector3D p = SampleVector(ch->mPositionKeys, ch->mNumPositionKeys, t, aiVector3D(0.0f, 0.0f, 0.0f));
            const aiQuaternion q = SampleQuat(ch->mRotationKeys, ch->mNumRotationKeys, t);
            const aiVector3D sc = SampleVector(ch->mScalingKeys, ch->mNumScalingKeys, t, aiVector3D(1.0f, 1.0f, 1.0f));
            kf.position = { p.x, p.y, p.z };
            kf.rotation = { q.x, q.y, q.z, q.w };
            kf.scale = { sc.x, sc.y, sc.z };
            channel.keyFrames.push_back(kf);
        }
        return channel;
    }
}

/*
*     ファイルからモデルをロード
*/
ModelLoadResult ModelLoader::LoadFromFile(const ComPtr<ID3D12Device>& device,
    const std::string& filepath, float scale)
{
    if (device == nullptr)
    {
        LOG->LogError("Device is null. Cannot load model: " + filepath);
        return {};
    }
    return upload(ParseFile(filepath, scale));
}

ModelCpuData ModelLoader::ParseFile(const std::string& filepath, float scale)
{
    ModelCpuData out{};

	const std::string ext = std::filesystem::path(filepath).extension().string();
    if (_stricmp(ext.c_str(), ".pmx") == 0)
    {
        if (!PMXLoader::Parse(filepath, scale, out))
            return out;   // success=false

        namespace fs = std::filesystem;
        fs::path base(filepath);
        for (auto& entry : fs::directory_iterator(base.parent_path()))
        {
            if (entry.path().extension() == ".vmd")
            {
                AnimationClip vc = LoadVMDClip(entry.path().string(), out.skeleton);
                if (!vc.channels.empty() || !vc.morphChannels.empty()) out.clips.push_back(std::move(vc));
            }
        }
    }
    else
    {

        Assimp::Importer importer;

        const unsigned int flags =
            aiProcess_Triangulate |
            aiProcess_GenSmoothNormals |
            aiProcess_CalcTangentSpace |
            aiProcess_JoinIdenticalVertices |
            aiProcess_FlipUVs |
            aiProcess_ConvertToLeftHanded;

        // モデル読み込み
        const aiScene* scene = importer.ReadFile(filepath, flags);

        // エラー判定
        if (scene == nullptr || !scene->HasMeshes())
        {
            LOG->LogError("Failed to load model: " + filepath + " - " + importer.GetErrorString());
            return out;   // success=false
        }

        // FBX は Z が上のことが多く、その補正がルートノードの変換に入っている。
        // 以前はここを読んでいなかったので、モデルが倒れて出ていた
        // (スキンがある場合はスケルトン側に同じ行列が入るので、ここでは焼かない)
        const bool hasBones = [scene]()
            {
                for (unsigned int i = 0; i < scene->mNumMeshes; ++i)
                    if (scene->mMeshes[i]->HasBones()) return true;
                return false;
            }();

        // 回転だけ取り出す。ルートには単位変換(cm → m の 100 倍など)も入っていて、
        // それを焼くと Transform 側の既定スケールと二重になり、モデルが巨大化する
        aiMatrix4x4 rootT;
        if (!hasBones && scene->mRootNode)
        {
            aiVector3D rootScale, rootPos;
            aiQuaternion rootRot;
            scene->mRootNode->mTransformation.Decompose(rootScale, rootRot, rootPos);
            rootT = aiMatrix4x4(rootRot.GetMatrix());
        }

        aiMatrix3x3 rootN(rootT);	// 法線 / 接線は平行移動を含めない
        rootN.Inverse().Transpose();

        // メッシュを持っているノードの名前(メッシュ番号 → ノード名)。
        // 骨のあるモデルに混じった骨なしのメッシュ(手の剣・顔・肩当てなど)は、
        // 頂点がそのノードの空間で入っているので、ノードに付いて動かす必要がある
        std::unordered_map<unsigned int, std::string> meshOwner;
        if (hasBones && scene->mRootNode)
        {
            std::vector<const aiNode*> stack{ scene->mRootNode };
            while (!stack.empty())
            {
                const aiNode* n = stack.back();
                stack.pop_back();
                for (unsigned int i = 0; i < n->mNumMeshes; ++i) meshOwner.emplace(n->mMeshes[i], n->mName.C_Str());
                for (unsigned int i = 0; i < n->mNumChildren; ++i) stack.push_back(n->mChildren[i]);
            }
        }

        // メッシュの処理
        for (unsigned int meshIndex = 0; meshIndex < scene->mNumMeshes; ++meshIndex)
        {
            const aiMesh* mesh = scene->mMeshes[meshIndex];
            const std::uint32_t baseVertex = static_cast<std::uint32_t>(out.vertices.size());

            out.vertices.reserve(out.vertices.size() + mesh->mNumVertices);

            for (unsigned int i = 0; i < mesh->mNumVertices; ++i)
            {
                Vertex v{};
                aiVector3D pos = mesh->mVertices[i];
                pos *= rootT;
                v.position = { pos.x * scale, pos.y * scale, pos.z * scale };

                if (mesh->HasNormals())
                {
                    aiVector3D n = mesh->mNormals[i];
                    n = (rootN * n).Normalize();
                    v.normal = { n.x, n.y, n.z };
                }
                else
                {
                    v.normal = { 0.0f, 1.0f, 0.0f };
                }

                if (mesh->HasTangentsAndBitangents())
                {
                    aiVector3D t = mesh->mTangents[i];
                    t = (rootN * t).Normalize();
                    v.tangent = { t.x, t.y, t.z };
                }
                else
                {
                    v.tangent = { 1.0f, 0.0f, 0.0f };
                }

                if (mesh->HasVertexColors(0))
                {
                    const aiColor4D& c = mesh->mColors[0][i];
                    v.col = { c.r, c.g, c.b, c.a };
                }
                else
                {
                    v.col = { 1.0f, 1.0f, 1.0f, 1.0f };
                }

                if (mesh->HasTextureCoords(0))
                {
                    const aiVector3D& uv = mesh->mTextureCoords[0][i];
                    v.uv = { uv.x, uv.y };
                }
                else
                {
                    v.uv = { 0.0f, 0.0f };
                }

                out.vertices.push_back(v);
            }

            // スキンの影響度バッファ拡張
            if (out.skinData.infuences.size() < out.vertices.size())
            {
                out.skinData.infuences.resize(out.vertices.size());
            }

            // ボーンの処理
            for (unsigned int i = 0; i < mesh->mNumBones; ++i)
            {
                const aiBone* bone = mesh->mBones[i];
                const std::uint16_t boneIndex = GetOrAddBoneIndex(bone, out.skinData);

                for (unsigned int w = 0; w < bone->mNumWeights; ++w)
                {
                    const aiVertexWeight& weight = bone->mWeights[w];
                    const std::uint32_t vertexID = baseVertex + weight.mVertexId;
                    AddInfluence(out.skinData.infuences[vertexID], boneIndex, weight.mWeight);
                }
            }

            // 骨なしのメッシュは、持ち主のノードを「重み 1 の骨」として付ける。
            // オフセット行列は単位行列でよい(頂点がすでにノードのローカル空間にあるので、
            // ノードのモデル空間の行列を掛けるだけで置き場所に行く)。
            // 付けないと重みが 0 のまま描かれ、手に持つはずの剣や顔が足元に転がって出る
            if (hasBones && mesh->mNumBones == 0)
            {
                auto owner = meshOwner.find(meshIndex);
                if (owner != meshOwner.end())
                {
                    // 名前で引く表には入れない。同じノードが本物の骨でもあると、
                    // 本物のオフセット行列とこちらの単位行列が取り違えられるため
                    const std::uint16_t boneIndex = static_cast<std::uint16_t>(out.skinData.boneNames.size());
                    out.skinData.boneNames.push_back(owner->second);
                    out.skinData.offsetMatrices.push_back(ToFloat4x4(aiMatrix4x4()));
                    for (unsigned int i = 0; i < mesh->mNumVertices; ++i)
                    {
                        AddInfluence(out.skinData.infuences[baseVertex + i], boneIndex, 1.0f);
                    }
                }
            }

            // 面（インデックス）の処理
            const std::uint32_t indexStart = static_cast<std::uint32_t>(out.indices.size());
            for (unsigned int f = 0; f < mesh->mNumFaces; ++f)
            {
                const aiFace& face = mesh->mFaces[f];
                if (face.mNumIndices != 3) { LOG->LogError("三角形ではない面が見つかりました: " + std::to_string(meshIndex)); continue; }
                out.indices.push_back(baseVertex + face.mIndices[0]);
                out.indices.push_back(baseVertex + face.mIndices[1]);
                out.indices.push_back(baseVertex + face.mIndices[2]);
            }
            const std::uint32_t indexCount =
                static_cast<std::uint32_t>(out.indices.size()) - indexStart;

            // このaiMesh = 1サブメッシュ（materialIndexで後述のmaterialsを参照）
            out.subMeshes.push_back(SubMesh{ indexStart, indexCount, mesh->mMaterialIndex });
        }

        NormalizeInfluence(out.skinData.infuences);
        if (scene->mRootNode)
        {
            AddSkeletonNode(scene->mRootNode, -1, out.skeleton);

            // ルートの変換は ConvertToLeftHanded が頂点側にも入れているので、
            // ここで持つと軸の補正が二重にかかってモデルがひっくり返る。
            // (assimp でいう globalInverseTransform を掛けるのと同じ意味)
            if (!out.skeleton.nodes.empty())
            {
                DirectX::XMStoreFloat4x4(&out.skeleton.nodes[0].localTransform,
                    DirectX::XMMatrixIdentity());
            }
        }

        //スキン影響を頂点バッファへ転機
        const size_t vcount = out.vertices.size();
        if (out.skinData.infuences.size() == vcount)
        {
            for (size_t i = 0; i < vcount; ++i)
            {
                const auto& inf = out.skinData.infuences[i];
                for (int k = 0; k < 4; ++k)
                {
					out.vertices[i].boneIndices[k] = inf.indices[k];
					out.vertices[i].boneWeights[k] = inf.weights[k];
                }
            }
        }

        if (out.vertices.empty() && out.indices.empty())
        {
            LOG->LogError("No valid vertices or indices found in model: " + filepath);
            return out;   // success=false
        }

        // --- マテリアル（テクスチャパス）処理：GPUは触らずパス/データだけ抽出 ---
        const std::filesystem::path modelPath(filepath);
        const std::filesystem::path baseDir = modelPath.parent_path();

        // ファイル名を basename 化し textures/ or 直下から実在パスを探す（.exr→.png）
        auto findInFolders = [&](std::filesystem::path fname) -> std::wstring
            {
                if (fname.extension() == ".exr") fname.replace_extension(".png");
                for (const auto& dir : { baseDir / "textures", baseDir })
                {
                    std::filesystem::path cand = dir / fname;
                    if (std::filesystem::exists(cand)) return cand.wstring();
                }
                return L"";
            };

        // ---- glb / gltf埋め込みテクスチャをメモリ空でコード
        auto decodeEmbedded = [&](const aiTexture* tex)-> std::shared_ptr<DecodedImage>
            {
                if (tex == nullptr)
                {
                    return nullptr;
                }

                DirectX::TexMetadata meta{};
                DirectX::ScratchImage img{};

                if (tex->mHeight == 0)
                {
                    // png / jpg などが丸ごと埋まっている
                     // png / jpg などが丸ごと埋まっている
                    if (FAILED(DirectX::LoadFromWICMemory(reinterpret_cast<const std::uint8_t*>(tex->pcData), tex->mWidth,
                        DirectX::WIC_FLAGS_NONE, &meta, img)))
                        return nullptr;
                }
                else
                {
                    // 非圧縮 aiTexel
                    auto d = std::make_shared<DecodedImage>();
                    d->width = tex->mWidth;
					d->height = tex->mHeight;
                    d->pixels.resize(static_cast<size_t>(tex->mWidth)* tex->mHeight * 4);
                    for (size_t i = 0; i < static_cast<size_t>(tex->mWidth) * tex->mHeight; ++i)
                    {
						d->pixels[i * 4 + 0] = tex->pcData[i].r;
						d->pixels[i * 4 + 1] = tex->pcData[i].g;
						d->pixels[i * 4 + 2] = tex->pcData[i].b;
						d->pixels[i * 4 + 3] = tex->pcData[i].a;
                    }
					d->ok = true;
					return d;
                }

                const DirectX::Image* src = img.GetImage(0, 0, 0);
                if (src == nullptr) return nullptr;

                DirectX::ScratchImage converted{};
                if (meta.format != DXGI_FORMAT_R8G8B8A8_UNORM)
                {
                    if (FAILED(DirectX::Convert(*src, DXGI_FORMAT_R8G8B8A8_UNORM,
                        DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)))
                        return nullptr;
                    src = converted.GetImage(0, 0, 0);
                }

                auto d = std::make_shared<DecodedImage>();
                d->width = static_cast<UINT>(src->width);
                d->height = static_cast<UINT>(src->height);
                d->pixels.assign(src->pixels, src->pixels + src->rowPitch * src->height);
                d->ok = true;
                return d;
            };

        //1channelだけ取り出してRGB に複製
        auto extractChannel = [](const std::shared_ptr<DecodedImage>& srcImg, int ch)
            -> std::shared_ptr<DecodedImage>
            {
                if (srcImg == nullptr || !srcImg->ok) return nullptr;
                auto d = std::make_shared<DecodedImage>();
				d->width = srcImg->width;
                d->height = srcImg->height;
                d->pixels.resize(static_cast<size_t>(d->width) * d->height * 4);
                for (size_t i = 0; i + 3 < srcImg->pixels.size(); i += 4)
                {
                    const std::uint8_t v = srcImg->pixels[i + ch];
                    d->pixels[i + 0] = v;
                    d->pixels[i + 1] = v;
                    d->pixels[i + 2] = v;
                    d->pixels[i + 3] = 255;
                }
                d->ok = true;
                return d;
            };

        // 埋め込みテクスチャのでコード結果を "*0"単位でキャッシュ
        std::unordered_map<std::string, std::shared_ptr<DecodedImage>> embCache;
        auto embeddedOf = [&](const std::string& key) -> std::shared_ptr<DecodedImage>
            {
                auto it = embCache.find(key);
                if (it != embCache.end()) return it->second;
                const aiTexture* tex = nullptr;
                if (key.size() >= 2 && key[0] == '*')
                {
                    const unsigned int idx = static_cast<unsigned int>(std::atoi(key.c_str() + 1));
                    if (idx < scene->mNumTextures) tex = scene->mTextures[idx];
                }
                auto d = decodeEmbedded(tex);
                embCache[key] = d;
                return d;
            };

        // assimpが返すパスは basename 化して解決。
        // "*N"（glb の埋め込み）はファイル実体が無いので、その場でデコードして outImage に返す
        auto resolveByType = [&](const aiMaterial* mat, aiTextureType type,
            std::shared_ptr<DecodedImage>* outImage = nullptr) -> std::wstring
            {
                aiString p{};
                if (mat->GetTexture(type, 0, &p) != AI_SUCCESS) return L"";
                std::string s = p.C_Str();
                if (s.empty()) return L"";

                if (s[0] == '*')
                {
                    if (outImage != nullptr) *outImage = embeddedOf(s);
                    return L"";
                }
                return findInFolders(std::filesystem::path(s).filename());
            };

        // diffuseパスから兄弟マップを命名規則で派生（_diff→_metal 等）。拡張子は複数試す
        auto deriveSibling = [&](const std::wstring& diffuse,
            const std::wstring& fromKey, const std::wstring& toKey) -> std::wstring
            {
                if (diffuse.empty()) return L"";
                std::filesystem::path pd(diffuse);
                std::wstring stem = pd.stem().wstring();           // 例: bolt_..._diff_4k
                size_t at = stem.find(fromKey);
                if (at == std::wstring::npos) return L"";
                stem.replace(at, fromKey.size(), toKey);           // _diff → _metal
                for (const wchar_t* ext : { L".png", L".jpg", L".jpeg", L".tga" })
                {
                    std::filesystem::path cand = pd.parent_path() / (stem + ext);
                    if (std::filesystem::exists(cand)) return cand.wstring();
                }
                return L"";
            };

        auto HasMeaningfulChannel = [](const std::shared_ptr<DecodedImage>& img, int ch)->bool
            {
                if (img == nullptr || !img->ok) return false;
                double sum = 0.0f;
                size_t n = 0;
                for (size_t i = 0; i + 3 < img->pixels.size(); i += 4 * 64)
                {
                    sum += img->pixels[i + ch];
                    ++n;
                }
                return n > 0 && (sum / n) > 8.0;
            };

        // 法線マップを持つ（＝本体）マテリアルを優先して確定
        out.materials.resize(scene->mNumMaterials);
        for (unsigned int i = 0; i < scene->mNumMaterials; ++i)
        {
            const aiMaterial* material = scene->mMaterials[i];
            auto& dst = out.materials[i];

            std::shared_ptr<DecodedImage> embDiff, embNor, embORM, embEmi, embAO;

            std::wstring diff = resolveByType(material, aiTextureType_DIFFUSE, &embDiff);
            std::wstring nor = resolveByType(material, aiTextureType_NORMALS, &embNor);
            if (nor.empty() && embNor == nullptr) nor = deriveSibling(diff, L"_diff", L"_nor_gl");

            // 命名規則での派生（_diff → _metal / _rough）を優先（従来の fbx/obj 用）
            std::wstring metal = deriveSibling(diff, L"_diff", L"_metal");
            std::wstring rough = deriveSibling(diff, L"_diff", L"_rough");

            // 派生できなければ glTF の metallicRoughness を見る。
            // 同梱 assimp では UNKNOWN スロットに入る。1枚で G=rough / B=metal
            if (metal.empty() && rough.empty())
            {
                std::wstring orm = resolveByType(material, aiTextureType_UNKNOWN, &embORM);
                if (!orm.empty()) dst.ormPath = orm;
            }


            const std::wstring ao = resolveByType(material, aiTextureType_LIGHTMAP, &embAO);
            dst.occlusion = ao;

            // --- エミッシブ（発光）---
            const std::wstring emi = resolveByType(material, aiTextureType_EMISSIVE, &embEmi);

            aiColor3D ec(0.0f, 0.0f, 0.0f);
            if (material->Get(AI_MATKEY_COLOR_EMISSIVE, ec) == AI_SUCCESS)
                dst.emissiveColor = { ec.r, ec.g, ec.b, 1.0f };

            dst.emissive = emi;

            // 拡散色(OBJ の Kd / FBX の DiffuseColor)。テクスチャが無いときだけ色として使う。
            // テクスチャ付きの FBX は Kd が 0.8 などになっていることが多く、掛けると暗くなる
            aiColor4D kd(1.0f, 1.0f, 1.0f, 1.0f);
            if (diff.empty() && embDiff == nullptr &&
                material->Get(AI_MATKEY_COLOR_DIFFUSE, kd) == AI_SUCCESS)
            {
                dst.diffuseColor = { kd.r, kd.g, kd.b, 1.0f };
            }

            dst.diffuse = diff;
            dst.normal = nor;
            dst.metal = metal;
            dst.rough = rough;

            dst.diffuseImage = embDiff;
            dst.normalImage = embNor;
            if (embORM != nullptr)
            {
                dst.metalImage     = extractChannel(embORM, 2);   // B = metallic
                dst.roughImage     = extractChannel(embORM, 1);   // G = roughness
                

                // Rが実質真っ黒なら AO は入っていない
                // ここで 0 をつかむと間接光が全部消える
                if(ao.empty() && embAO == nullptr && HasMeaningfulChannel(embORM,0))
					dst.occlusionImage = extractChannel(embORM, 0);   // R = occlusion
            }
			if (embAO != nullptr)dst.occlusionImage = embAO;
            dst.emissiveImage = embEmi;
        }

        // ---- テクスチャの指定が無いマテリアルを、ファイル名の決まりで補う ---- //
        // Quaternius などの FBX はマテリアルにテクスチャを書いておらず、
        // 「<モデル名>_Texture.png」「<部品のノード名>_Texture.png」を横に置いて手で貼る前提になっている。
        // 何もしないと全身が拡散色(灰色)のままになる
        auto findConventional = [&](const std::string& stem) -> std::wstring
            {
                // "<名前>.png" までは見ない。同じ名前の無関係な画像(アイコンなど)を拾ってしまうため
                for (const char* suffix : { "_Texture.png", "_texture.png" })
                {
                    const std::wstring p = findInFolders(std::filesystem::path(stem + suffix));
                    if (!p.empty()) return p;
                }
                return L"";
            };
        auto hasDiffuse = [](const MaterialTextureSet& m) { return !m.diffuse.empty() || m.diffuseImage != nullptr; };

        // 部品ごとのテクスチャ(手に持った剣だけ別の絵、など)。
        // マテリアルを共有している部品もあるので、写しを作ってそのサブメッシュだけ付け替える
        if (out.subMeshes.size() == scene->mNumMeshes && scene->mRootNode)
        {
            std::unordered_map<unsigned int, std::string> owners;
            std::vector<const aiNode*> stack{ scene->mRootNode };
            while (!stack.empty())
            {
                const aiNode* n = stack.back();
                stack.pop_back();
                for (unsigned int i = 0; i < n->mNumMeshes; ++i) owners.emplace(n->mMeshes[i], n->mName.C_Str());
                for (unsigned int i = 0; i < n->mNumChildren; ++i) stack.push_back(n->mChildren[i]);
            }

            std::unordered_map<std::wstring, UINT> madeFor;	// テクスチャ → 作った写しの番号
            for (unsigned int m = 0; m < scene->mNumMeshes; ++m)
            {
                auto& sub = out.subMeshes[m];
                if (sub.materialIndex >= out.materials.size() || hasDiffuse(out.materials[sub.materialIndex])) continue;
                auto owner = owners.find(m);
                if (owner == owners.end()) continue;
                const std::wstring tex = findConventional(owner->second);
                if (tex.empty()) continue;

                auto made = madeFor.find(tex);
                if (made == madeFor.end())
                {
                    MaterialTextureSet copy = out.materials[sub.materialIndex];
                    copy.name += "_" + owner->second;
                    copy.diffuse = tex;
                    copy.diffuseColor = { 1.0f, 1.0f, 1.0f, 1.0f };	// 絵に灰色を掛けて暗くしない
                    out.materials.push_back(std::move(copy));
                    made = madeFor.emplace(tex, static_cast<UINT>(out.materials.size() - 1)).first;
                }
                sub.materialIndex = made->second;
            }
        }

        // 残りはモデル全体のテクスチャ(<モデル名>_Texture.png)
        const std::wstring modelTex = findConventional(modelPath.stem().string());
        if (!modelTex.empty())
        {
            for (auto& m : out.materials)
            {
                if (hasDiffuse(m)) continue;
                m.diffuse = modelTex;
                m.diffuseColor = { 1.0f, 1.0f, 1.0f, 1.0f };
            }
        }

        for (unsigned int a = 0; a < scene->mNumAnimations; ++a)
        {
            const aiAnimation* anim = scene->mAnimations[a];
            AnimationClip clip;
            clip.name = anim->mName.C_Str();
            clip.tickPerSecond = (anim->mTicksPerSecond != 0.0) ? (float)anim->mTicksPerSecond : 25.0f;
            clip.duration = (float)(anim->mDuration / clip.tickPerSecond);

            for (unsigned int c = 0; c < anim->mNumChannels; ++c)
            {
                const aiNodeAnim* ch = anim->mChannels[c];
                clip.channels.push_back(BuildChannel(ch, clip.tickPerSecond));
            }
            out.clips.push_back(std::move(clip));
        }
    }
    // --- 各マップを RGBA8 にデコード（このParseFileはワーカースレッドで実行される）---
    auto decode = [](const std::wstring& path) -> DecodedImage
        {
            DecodedImage d;
            if (path.empty()) return d;

            DirectX::TexMetadata meta{};
            DirectX::ScratchImage img{};

            const std::wstring ext = std::filesystem::path(path).extension().wstring();
            HRESULT hr;
            if (_wcsicmp(ext.c_str(), L".hdr") == 0)
                hr = DirectX::LoadFromHDRFile(path.c_str(), &meta, img);
            else if (_wcsicmp(ext.c_str(), L".tga") == 0)
                hr = DirectX::LoadFromTGAFile(path.c_str(), &meta, img);
            else if (_wcsicmp(ext.c_str(), L".dds") == 0)
                hr = DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, &meta, img);
            else
                hr = DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_NONE, &meta, img);

            if (FAILED(hr)) return d;

            const DirectX::Image* src = img.GetImage(0, 0, 0);
            if (src == nullptr) return d;

            // RGBA8 に統一（Material の CreateTextureFromRGBA が R8G8B8A8_UNORM 前提）
            DirectX::ScratchImage converted;
            if (meta.format != DXGI_FORMAT_R8G8B8A8_UNORM)
            {
                if (FAILED(DirectX::Convert(*src, DXGI_FORMAT_R8G8B8A8_UNORM,
                    DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)))
                    return d;
                src = converted.GetImage(0, 0, 0);
            }

            d.width = static_cast<UINT>(src->width);
            d.height = static_cast<UINT>(src->height);
            d.pixels.assign(src->pixels, src->pixels + src->rowPitch * src->height);
            d.ok = true;
            return d;
        };

    std::unordered_map<std::wstring, std::shared_ptr<DecodedImage>> imgCache;
    auto decodeCached = [&](const std::wstring& path) -> std::shared_ptr<DecodedImage>
        {
            if (path.empty()) return nullptr;
            auto it = imgCache.find(path);
            if (it != imgCache.end()) return it->second;   // 既出は共有
            auto d = std::make_shared<DecodedImage>(decode(path));
            imgCache[path] = d;
            return d;
        };

    // 1チャンネルだけ取り出して RGB に複製（シェーダーは metal/rough とも .r を読む）
    auto splitChannel = [](const std::shared_ptr<DecodedImage>& srcImg, int ch)
        -> std::shared_ptr<DecodedImage>
        {
            if (srcImg == nullptr || !srcImg->ok) return nullptr;
            auto d = std::make_shared<DecodedImage>();
            d->width  = srcImg->width;
            d->height = srcImg->height;
            d->pixels.resize(srcImg->pixels.size());
            for (size_t i = 0; i + 3 < srcImg->pixels.size(); i += 4)
            {
                const std::uint8_t v = srcImg->pixels[i + ch];
                d->pixels[i + 0] = v;
                d->pixels[i + 1] = v;
                d->pixels[i + 2] = v;
                d->pixels[i + 3] = 255;
            }
            d->ok = true;
            return d;
        };

    for (auto& set : out.materials)
    {
        // 埋め込み由来で既に入っているものはそのまま活かす
        if (set.diffuseImage == nullptr) set.diffuseImage = decodeCached(set.diffuse);
        if (set.normalImage  == nullptr) set.normalImage  = decodeCached(set.normal);
        if (set.emissiveImage == nullptr) set.emissiveImage = decodeCached(set.emissive);
		if (set.occlusionImage == nullptr) set.occlusionImage = decodeCached(set.occlusion);

        if (!set.ormPath.empty())
        {
            // glTF: 1枚の metallicRoughness を metal / rough に分解
            auto orm = decodeCached(set.ormPath);
            if (set.metalImage     == nullptr) set.metalImage     = splitChannel(orm, 2);   // B
            if (set.roughImage     == nullptr) set.roughImage     = splitChannel(orm, 1);   // G  // R
        }
        else
        {
            if (set.metalImage == nullptr) set.metalImage = decodeCached(set.metal);
            if (set.roughImage == nullptr) set.roughImage = decodeCached(set.rough);
        }
    }

    // 単一マテリアル互換：法線を持つ最初のマテリアルを従来フィールドにも入れる
    for (auto& m : out.materials)
        if (!m.normal.empty() || m.normalImage != nullptr)
        {
            out.diffuseTexturePath = m.diffuse; out.normalTexturePath = m.normal;
            out.metalTexturePath = m.metal;     out.roughTexturePath = m.rough;
            break;
        }

    int wv = 0;
    for (auto& v : out.vertices)
    {
        float s = v.boneWeights[0] + v.boneWeights[1] + v.boneWeights[2] + v.boneWeights[3];
        if (s > 0.01f) ++wv;
    }
    int matched = 0, total = 0;
    if (!out.clips.empty())
    {
        total = (int)out.clips[0].channels.size();
        for (auto& ch : out.clips[0].channels)
            if (out.skeleton.nameToIndex.count(ch.boneName)) ++matched;
    }

    // 骨やアニメの対応を調べるためのログ。骨の無いモデルでも毎回2行出ると、
    // 置物を並べたシーンでログが埋まるので、骨かアニメがあるときだけ出す
    if (wv > 0 || total > 0)
    {
        LOG->LogInfo("verts_with_weight=" + std::to_string(wv) + "/" + std::to_string(out.vertices.size()));
        LOG->LogInfo("matched_channels=" + std::to_string(matched) + "/" + std::to_string(total));
    }

	out.success = true;
    return out;
}

ModelLoadResult ModelLoader::upload(const ModelCpuData& cpu)
{
	auto device = APP->GetDevice();
    ModelLoadResult result{};
    if (device == nullptr || !cpu.success) return result;

    auto mesh = std::make_shared<Mesh>();
    mesh->Init(device, cpu.vertices, cpu.indices,
        cpu.subMeshes.empty() ? nullptr : &cpu.subMeshes);
    result.mesh                 = mesh;
	result.subMeshes            = std::move(cpu.subMeshes);
	result.materials            = std::move(cpu.materials);
    result.diffuseTexturePath   = std::move(cpu.diffuseTexturePath);
	result.normalTexturePath    = std::move(cpu.normalTexturePath);
	result.metalTexturePath     = std::move(cpu.metalTexturePath);
	result.roughTexturePath     = std::move(cpu.roughTexturePath);
    result.diffusetextureData   = std::move(cpu.diffuseTextureData); 
	result.clips                = std::move(cpu.clips);
    result.skeleton             = std::move(cpu.skeleton);
    result.skinData             = std::move(cpu.skinData);
	result.morphs               = std::move(cpu.morphs);
	result.physics              = std::move(cpu.physics);
    return result;
}

std::vector<AnimationClip> ModelLoader::LoadAnimationsOnly(const std::string& filepath)
{
    std::vector<AnimationClip> clips;
    Assimp::Importer importer;
    const aiScene* scene = importer.ReadFile(filepath,
        aiProcess_Triangulate | aiProcess_ConvertToLeftHanded);
    if (!scene) { LOG->LogError("anim load failed: " + filepath); return clips; }

    for (unsigned int a = 0; a < scene->mNumAnimations; ++a)
    {
        const aiAnimation* anim = scene->mAnimations[a];
        AnimationClip clip;
        // アニメーション名を使う。無い場合だけファイル名にする
        // (1つの fbx に Idle / Walk などが複数入っているので、ファイル名だと全部同じ名前になる)
        clip.name = (anim->mName.length > 0)
            ? std::string(anim->mName.C_Str())
            : std::filesystem::path(filepath).stem().string()
                + (scene->mNumAnimations > 1 ? "_" + std::to_string(a) : "");
        clip.tickPerSecond = (anim->mTicksPerSecond != 0.0) ? (float)anim->mTicksPerSecond : 30.0f;
        clip.duration = (float)(anim->mDuration / clip.tickPerSecond);

        for (unsigned int c = 0; c < anim->mNumChannels; ++c)
        {
            const aiNodeAnim* ch = anim->mChannels[c];
            clip.channels.push_back(BuildChannel(ch, clip.tickPerSecond));
        }
        clips.push_back(std::move(clip));
    }
    LOG->LogInfo("anim loaded: " + filepath + " clips=" + std::to_string(clips.size()));
    return clips;
}

AnimationClip ModelLoader::LoadVMDClip(const std::string& path, const Skeleton& skeleton)
{
    AnimationClip clip;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) { LOG->LogError("VMD open failed: " + path); return clip; }
    std::vector<char> buf((std::istreambuf_iterator<char>(ifs)), {});
    const char* d = buf.data();
    if (buf.size() < 54) return clip;

    size_t o = 50;   // 30(signature)+20(model name)
    std::uint32_t count; std::memcpy(&count, d + o, 4); o += 4;

    std::unordered_map<std::string, BoneAnimationChannel> channels;
    float maxTime = 0.0f;

    for (std::uint32_t i = 0; i < count; ++i)
    {
        char nameBuf[16] = {};
        std::memcpy(nameBuf, d + o, 15); o += 15;
        const std::string name = ShiftJisUtf8(std::string(nameBuf));

        std::uint32_t frame; std::memcpy(&frame, d + o, 4); o += 4;
        float pos[3];  std::memcpy(pos, d + o, 12); o += 12;
        float quat[4]; std::memcpy(quat, d + o, 16); o += 16;  // x,y,z,w
        o += 64;   // 補間パラメータ(今回は線形/slerp)

        auto it = skeleton.nameToIndex.find(name);
        if (it == skeleton.nameToIndex.end()) continue;   // モデルに無いボーンはスキップ
        const auto& node = skeleton.nodes[it->second];

        // バインドオフセット = ローカル変換の平行移動成分
        const float3 bindOff = { node.localTransform._41, node.localTransform._42, node.localTransform._43 };

        KeyFrame kf;
        kf.time = frame / 30.0f;
        kf.position = { bindOff.x + pos[0], bindOff.y + pos[1], bindOff.z + pos[2] };
        kf.rotation = { quat[0], quat[1], quat[2], quat[3] };
        kf.scale = { 1,1,1 };

        auto& ch = channels[name];
        ch.boneName = name;
        ch.keyFrames.push_back(kf);
        maxTime = std::max(maxTime, kf.time);
    }

    // ---- 表情モーフセクション ----
    // ボーンキーの直後に [4]表情数 + [23 x N]表情キー が続く
    // (15:名前 + 4:フレーム + 4:重み)
    if (o + 4 <= buf.size())
    {
        std::uint32_t morphCount; std::memcpy(&morphCount, d + o, 4); o += 4;

        std::unordered_map<std::string, MorphAnimationChannel> morphChannels;
        for (std::uint32_t i = 0; i < morphCount; ++i)
        {
            if (o + 23 > buf.size()) break;   // 壊れたVMD対策

            char nameBuf[16] = {};
            std::memcpy(nameBuf, d + o, 15); o += 15;
            const std::string name = ShiftJisUtf8(std::string(nameBuf));

            std::uint32_t frame; std::memcpy(&frame, d + o, 4); o += 4;
            float weight;        std::memcpy(&weight, d + o, 4); o += 4;

            MorphKeyFrame kf;
            kf.time = frame / 30.0f;
            kf.weight = weight;

            auto& mc = morphChannels[name];
            mc.morphName = name;
            mc.keyFrames.push_back(kf);
            maxTime = std::max(maxTime, kf.time);
        }

        for (auto& [name, mc] : morphChannels)
        {
            std::sort(mc.keyFrames.begin(), mc.keyFrames.end(),
                [](const MorphKeyFrame& a, const MorphKeyFrame& b) { return a.time < b.time; });
            clip.morphChannels.push_back(std::move(mc));
        }
    }

    for (auto& [name, ch] : channels)
    {
        std::sort(ch.keyFrames.begin(), ch.keyFrames.end(),
            [](const KeyFrame& a, const KeyFrame& b) { return a.time < b.time; });
        clip.channels.push_back(std::move(ch));
    }
    clip.name = std::filesystem::path(path).stem().string();
    clip.tickPerSecond = 30.0f;
    clip.duration = maxTime;
    LOG->LogInfo("VMD loaded: " + path + " ch=" + std::to_string(clip.channels.size()) + " morph=" + std::to_string(clip.morphChannels.size())
        + " dur=" + std::to_string(clip.duration));
    return clip;
}

CameraClip ModelLoader::LoadVMDCameraClip(const std::string& path)
{
    CameraClip clip;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
    {
        LOG->LogError("VMD camera open failed: " + path);
		return clip;
    }
    std::vector<char> buf((std::istreambuf_iterator<char>(ifs)), {});
    const char* d = buf.data();
    const size_t size = buf.size();
    if (size < 54) return clip;

	size_t o = 50;   // 30(signature)+20(model name)

    // ボーンフレームを読み飛ばす
    std::uint32_t boneCount;
	std::memcpy(&boneCount, d + o, 4); o += 4;
    o += (size_t)boneCount * 111;

    // モーフフレームも読み飛ばす
    if (o + 4 > size) return clip;
    std::uint32_t morphCount;
	std::memcpy(&morphCount, d + o, 4); o += 4;
    o += (size_t)morphCount * 23;

    // カメラフレームを読み込む
    if (o + 4 > size) return clip;
	std::uint32_t cameraCount;
    std::memcpy(&cameraCount, d + 0, 4); o += 4;

    for (std::uint32_t i = 0; i < cameraCount; ++i)
    {
        if (o + 61 > size) break;
        CameraKeyFrame kf{};
        std::uint32_t frame; std::memcpy(&frame, d + o, 4);  o += 4;
        std::memcpy(&kf.distance, d + o, 4);                 o += 4;
        std::memcpy(&kf.target, d + o, 12);                  o += 12;
        std::memcpy(&kf.rotation, d + o, 12);                o += 12;
        o += 24;                                             // 補間ベジェ(まずは線形)
        std::uint32_t fov; std::memcpy(&fov, d + o, 4);      o += 4;
        o += 1;                                              // パースペクティブフラグ
        kf.time = frame / 30.0f;
        kf.fovY = (float)fov;
        clip.keys.push_back(kf);
        clip.duration = std::max(clip.duration, kf.time);
    }
    std::sort(clip.keys.begin(),clip.keys.end(),
        [](const CameraKeyFrame& a, const CameraKeyFrame& b) {return a.time < b.time; });
    LOG->LogInfo("VMD camera loaded: " + path + " keys=" + std::to_string(clip.keys.size()));
    return clip;
}

void ModelLoader::ApplyPendingSubMaterials(MaterialComponent& mc)
{
    const auto& pending = mc.pendingSubs;

    for (size_t i = 0; i < pending.size() && i < mc.materials.size(); ++i)
    {
        auto& sm = mc.materials[i];
        if (!sm) continue;
        sm->shaderName = pending[i].shaderName;
        sm->roughness = pending[i].roughness;
        sm->metallic = pending[i].metallic;
        sm->sssStrength = pending[i].sssStrength;
        sm->sssWrap = pending[i].sssWrap;
        sm->sssTrans = pending[i].sssTrans;
        sm->sheen = pending[i].sheen;
        sm->sssColor = pending[i].sssColor;
        sm->baseAlpha = pending[i].baseAlpha;
        sm->reflectStrength = pending[i].reflectStrength;
        sm->reflectFade = pending[i].reflectFade;
        sm->reflectBlur = pending[i].reflectBlur;
        sm->emissiveColor = pending[i].emissiveColor;
        sm->emissiveStrength = pending[i].emissiveStrength;
        // 以前のシーンには無い項目。保存されていたときだけ上書きする
        if (pending[i].baseColor)    sm->baseColor = *pending[i].baseColor;
        if (pending[i].rimColor)     sm->rimColor = *pending[i].rimColor;
        if (pending[i].outlineWidth) sm->outlineWidth = *pending[i].outlineWidth;
        if (pending[i].isFace)       sm->isFace = *pending[i].isFace;
    }

    // --- .mat が割り当てられていたスロットは共有インスタンスに差し替える ---
    mc.materialAssets.resize(mc.materials.size());
    for (size_t i = 0; i < pending.size() && i < mc.materials.size(); ++i)
    {
        if (pending[i].materialAsset.empty()) continue;

        if (auto shared = MaterialLibrary::Get().Load(pending[i].materialAsset))
        {
            mc.materials[i] = shared;
            mc.materialAssets[i] = pending[i].materialAsset;
        }
    }
    if (!mc.materials.empty()) mc.material = mc.materials[0];
    mc.pendingSubs.clear();
}

// ------------------------------------------------------------------ //
//                  読み込んだモデルの使い回し                            //
// ------------------------------------------------------------------ //
// 同じファイルを Entity ごとに読むと、解析も GPU への転送もその数だけ走り、メモリも倍々に増える。
// 骨もアニメも無いモデルに限り、メッシュとマテリアルを shared_ptr で共有する。
// マテリアルを共有するので、インスペクタで1つの色を変えると同じモデル全部が変わる
// (Unity の sharedMaterial と同じ扱い)。

namespace
{
    struct S_SHARED_MODEL
    {
        std::shared_ptr<Mesh> mesh;
        MaterialComponent material;
    };

    /// @brief 読み込み中に来た、同じファイルの依頼
    struct S_MODEL_WAITER
    {
        World* world;
        std::uint32_t entity;
        Scene* scene;
        bool applyDefaultTransformScale;
    };

    std::unordered_map<std::string, S_SHARED_MODEL> g_SharedModels;
    std::unordered_map<std::string, std::vector<S_MODEL_WAITER>> g_WaitingModels;

    // 骨やアニメがあって共有できないと分かったファイル。
    // 覚えておかないと、同じモデルを何体も置いたときに1体ずつ順番に読むことになる
    std::unordered_set<std::string> g_UnsharableModels;

    /// @brief 新しく置いたときだけ、形式ごとの既定の大きさにする(シーン復元時は保存値を尊重)
    void ApplyDefaultScale(World& world, std::uint32_t entity, const std::string& modelpath, bool apply)
    {
        if (!apply || !world.HasComponent<TransformComponent>(entity)) return;
        auto& tr = world.GetComponent<TransformComponent>(entity);
        if (modelpath.ends_with(".fbx"))      tr.scale = float3(0.01f, 0.01f, 0.01f);
        else if (modelpath.ends_with(".pmx"))  tr.scale = float3(0.1f, 0.1f, 0.1f);
        tr.RebuildWorld();
    }

    /// @brief 読み込み中に隠された設定を引き継いで MeshComponent を付ける
    void AttachMesh(World& world, std::uint32_t entity, const std::shared_ptr<Mesh>& mesh, const std::string& modelpath)
    {
        MeshComponent meshc{ mesh };
        meshc.FilePath = modelpath;
        if (world.HasComponent<MeshComponent>(entity))
            meshc.visible = world.GetComponent<MeshComponent>(entity).visible;
        world.AddComponent<MeshComponent>(entity, meshc);
    }

    /// @brief シーンでマテリアルを上書きしている Entity は、共有すると上書きが全員に効いてしまう
    bool HasMaterialOverride(World& world, std::uint32_t entity)
    {
        if (!world.HasComponent<MaterialComponent>(entity)) return false;
        const auto& mc = world.GetComponent<MaterialComponent>(entity);
        return !mc.pendingSubs.empty() || !mc.FilePath.empty() || !mc.RampFilePath.empty() ||
            (!mc.shaderName.empty() && mc.shaderName != "Basic");
    }

    void ApplySharedModel(World& world, std::uint32_t entity, const std::string& modelpath,
        const S_SHARED_MODEL& shared, bool applyDefaultTransformScale)
    {
        if (!world.IsEntityAlive(entity)) return;
        ApplyDefaultScale(world, entity, modelpath, applyDefaultTransformScale);
        AttachMesh(world, entity, shared.mesh, modelpath);
        world.AddComponent<MaterialComponent>(entity, shared.material);
    }

    /// @brief 読み込みを担当した Entity が使えなかったとき、待っていた分に読み直してもらう
    void RequeueWaiters(const std::string& modelpath)
    {
        auto it = g_WaitingModels.find(modelpath);
        if (it == g_WaitingModels.end()) return;
        auto waiters = std::move(it->second);
        g_WaitingModels.erase(it);
        for (const auto& w : waiters)
        {
            ModelLoader::PopulateModelEntity(*w.world, w.entity, modelpath, w.scene,
                -1, false, {}, w.applyDefaultTransformScale);
        }
    }
}

void ModelLoader::ClearSharedModels()
{
    g_SharedModels.clear();
    g_WaitingModels.clear();
    g_UnsharableModels.clear();
}

void ModelLoader::PopulateModelEntity(
    World& world, std::uint32_t entity,
    const std::string& modelpath, Scene* scene,
    int restoreClip, bool restorePlaying,
    const std::vector<std::string>& extraVmds,
    bool applyDefaultTransformScale)
{
    // 読み終わっている / 読み込み中なら、ファイルは読まずに結果を待つ
    const bool canShare = !HasMaterialOverride(world, entity) && !g_UnsharableModels.count(modelpath);
    if (canShare)
    {
        if (auto it = g_SharedModels.find(modelpath); it != g_SharedModels.end())
        {
            ApplySharedModel(world, entity, modelpath, it->second, applyDefaultTransformScale);
            return;
        }
        if (auto it = g_WaitingModels.find(modelpath); it != g_WaitingModels.end())
        {
            it->second.push_back({ &world, entity, scene, applyDefaultTransformScale });
            return;
        }
        g_WaitingModels[modelpath];   // この Entity が読む。あとから来た分はここに並ぶ
    }

    AsyncLoader::Get().LoadModelAsync(modelpath, 1.0f,
        [&world, entity, modelpath, scene, restoreClip, restorePlaying, extraVmds, applyDefaultTransformScale, canShare]
        (ModelLoadResult result)
        {
            if (!world.IsEntityAlive(entity) || !result.mesh)
            {
                if (canShare) RequeueWaiters(modelpath);
                return;
            }

            // 骨かアニメがあるモデルは Entity ごとに姿勢が違うので共有しない
            const bool animated = !result.clips.empty() || !result.skinData.boneNames.empty();

            // Transformスケール(新規スポーン時のみ設定。復元時は保存値を尊重)
            ApplyDefaultScale(world, entity, modelpath, applyDefaultTransformScale);

            // Mesh
            AttachMesh(world, entity, result.mesh, modelpath);

            MaterialComponent mc{};

            // --- アニメーション/物理/モーフ ---
            if (!result.clips.empty() || !result.skinData.boneNames.empty())
            {
                AnimatorComponent an;
                an.skeleton = std::move(result.skeleton);
                an.skinData = std::move(result.skinData);
                an.clips = std::move(result.clips);   // フォルダVMDはParseFileで既に格納済み
                an.morphs = std::move(result.morphs);
                an.morphWeights.assign(an.morphs.morphs.size(), 0.0f);

                if (world.HasComponent<AnimatorComponent>(entity))
                {
					const auto& old = world.GetComponent<AnimatorComponent>(entity);
					an.clipPathsStr = old.clipPathsStr;
                    an.clipsRestored = false;
					an.time = old.time;
                    an.playing = old.playing;

                    // 選択中クリップも引き継ぐ。ここで捨てると、シーン復元で
                    // Reflect が入れた値がモデル読み込み完了時に消える
                    an.currentClip = old.currentClip;
                    an.currentClipName = old.currentClipName;
                }

                // 物理（揺れものは Kawaii Physics へ全面移行。PMX の剛体から自動生成する）
                if (!result.physics.rigidBodies.empty())
                {
                    auto kp = KawaiiPhysicsComponent{};
                    kp.impl = std::make_shared<KawaiiPhysics>();
                    kp.sourcePhysics = result.physics;   // 再生成用に保持
                    KawaiiAutoSetupFromPmx(an.skeleton, result.physics, kp.settings);
                    kp.configStr = KawaiiSerialize(kp.settings);
                    kp.configRestored = true;            // 生成済みなので復元しない
                    world.AddComponent<KawaiiPhysicsComponent>(entity, std::move(kp));
                }

                // 兄弟FBXアニメ("stem_..."形式)を追加
                namespace fs = std::filesystem;
                fs::path base(modelpath);
                std::string stem = base.stem().string();
                for (auto& entry : fs::directory_iterator(base.parent_path()))
                {
                    std::string fn = entry.path().stem().string();
                    if (entry.path().extension() == ".fbx" && fn != stem &&
                        fn.rfind(stem + "_", 0) == 0)
                    {
                        auto extra = ModelLoader::LoadAnimationsOnly(entry.path().string());
                        for (auto& c : extra) an.clips.push_back(std::move(c));
                    }
                }

                // --- シーン復元: 手動追加VMDの再ロード＋再生状態 ---
                an.extraClipNames = extraVmds;
                for (const auto& vmd : extraVmds)
                {
                    AnimationClip vc = ModelLoader::LoadVMDClip(vmd, an.skeleton);
                    if (!vc.channels.empty() || !vc.morphChannels.empty()) an.clips.push_back(std::move(vc));
                }
                if (restoreClip >= 0 && restoreClip < (int)an.clips.size())
                    an.currentClip = restoreClip;
                an.playing = restorePlaying;

                world.AddComponent<AnimatorComponent>(entity, std::move(an));
                mc.shaderName = modelpath.ends_with(".pmx") ? "SkinnedToon" : "SkinnedPBR";
            }

            // --- シーン復元値の引き継ぎ---
            std::vector<SubMaterialRestore> pending;
            if (world.HasComponent<MaterialComponent>(entity))
            {
                const auto& old = world.GetComponent<MaterialComponent>(entity);
                if (!old.shaderName.empty() && old.shaderName != "Basic")
                    mc.shaderName = old.shaderName;         // 復元値を優先
                mc.FilePath = old.FilePath;
                mc.RampFilePath = old.RampFilePath;
                pending = old.pendingSubs;
            }

            // 骨のあるモデルに、骨なし用のシェーダー("Toon" など)を引き継ぐと、
            // 頂点シェーダーがスキニングをせず T ポーズのまま固まる。
            // 同じ見た目の Skinned 版があればそちらに差し替える
            // (スクリプトが SetMesh で骨なしのモデルから差し替えたときに起きる)
            if (animated && mc.shaderName.rfind("Skinned", 0) != 0 && mc.shaderName != "Genshin_Toon")
            {
                const std::string skinned = "Skinned" + mc.shaderName;
                if (APP != nullptr && APP->HasShaderPass(skinned)) mc.shaderName = skinned;
            }

            // マテリアル
            mc.materials = BuildMaterials(result, "PBR");
            for (size_t i = 0; i < mc.materials.size(); ++i)
                mc.materialnames.push_back(result.materials[i].name);
           // if (!mc.materials.empty()) mc.material = mc.materials[0];

            mc.pendingSubs = pending;
			ApplyPendingSubMaterials(mc);

            // シーンに保存されていたテクスチャを貼り直す
            // (以前はパスを引き継ぐだけで、インスペクタの「適用」を押すまで反映されなかった)
            if (mc.material && !mc.FilePath.empty())
            {
                mc.material->SetTextureFromFile(
                    std::filesystem::path(ResolveAssetPath(mc.FilePath)).wstring());
            }
            if (mc.material && !mc.RampFilePath.empty())
            {
                mc.material->SetToonRampTexture(
                    std::filesystem::path(ResolveAssetPath(mc.RampFilePath)).wstring());
            }

            world.AddComponent<MaterialComponent>(entity, mc);

            if (!canShare) return;
            if (animated)
            {
                // 共有しない。待っていた分はそれぞれ自分で読む(並べて読めるよう先に印を付ける)
                g_UnsharableModels.insert(modelpath);
                RequeueWaiters(modelpath);
                return;
            }

            // 共有用に覚えて、待っていた Entity にも配る
            S_SHARED_MODEL shared{ result.mesh, mc };
            shared.material.pendingSubs.clear();
            g_SharedModels[modelpath] = shared;

            auto it = g_WaitingModels.find(modelpath);
            if (it != g_WaitingModels.end())
            {
                auto waiters = std::move(it->second);
                g_WaitingModels.erase(it);
                for (const auto& w : waiters)
                {
                    ApplySharedModel(*w.world, w.entity, modelpath, shared, w.applyDefaultTransformScale);
                }
            }
        });
}