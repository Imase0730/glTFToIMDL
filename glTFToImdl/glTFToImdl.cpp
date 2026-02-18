//--------------------------------------------------------------------------------------
// File: glTFToImdl.cpp
//
// glb形式のファイルを独自形式のモデルデータ(.imdl)に変換するツール
//
// Date: 2026.2.17
// Author: Hideyasu Imase
//--------------------------------------------------------------------------------------

// ------------------------------------------------------------ //
// モデルデータフォーマット
//
// ファイルヘッダ (FileHeader)
//   uint32_t magic      // 'IMDL'
//   uint32_t version    // 1
//   uint32_t chunkCount // 5
//
// ----- チャンク -----
//
// 1. テクスチャチャンク (CHUNK_TEXTURE)
//   uint32_t textureCount
//   テクスチャごとに以下を繰り返す
//     uint32_t type       // TextureType enum
//     uint32_t size       // DDS データサイズ
//     uint8_t[size] data  // DDS 本体データ
//
// 2. マテリアルチャンク (CHUNK_MATERIAL)
//   uint32_t materialCount
//   Material[materialCount] // MaterialInfo 構造体配列
//
// 3. メッシュチャンク (CHUNK_MESH)
//   uint32_t meshCount
//   MeshInfo[meshCount] // MeshInfo 構造体配列
//
// 4. 頂点チャンク (CHUNK_VERTEX)
//   uint32_t vertexCount
//   VertexPositionNormalTextureTangent[vertexCount] // 頂点配列
//
// 5. インデックスチャンク(CHUNK_INDEX)
//   uint32_t indexCount
//   uint32_t[indexCount] // インデックス配列
//
// ------------------------------------------------------------ //

#include <iostream>
#include <windows.h>
#include <wrl.h>
#include <vector>
#include <fstream>
#include <string>
#include <d3d11.h>
#include "DirectXTex.h"
#include "../Common/cxxopts.hpp"
#include "../Common/BinaryWriter.h"
#include "../Common/ChunkIO.h"
#include "../Common/Imdl.h"

using namespace DirectX;
using namespace Imase;

#pragma comment(lib, "d3d11.lib")

#define TINYGLTF_IMPLEMENTATION
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "tiny_gltf.h"

// UTF-16 → UTF-8 変換
static std::string WStringToUtf8(const std::wstring& ws)
{
    int size = WideCharToMultiByte(
        CP_UTF8, 0,
        ws.c_str(), -1,
        nullptr, 0,
        nullptr, nullptr);

    std::string result(size - 1, 0);

    WideCharToMultiByte(
        CP_UTF8, 0,
        ws.c_str(), -1,
        result.data(), size,
        nullptr, nullptr);

    return result;
}

// ヘルプ表示
static void Help()
{
    std::cout <<
        "Usage:\n"
        "  glTFToImdl <input.glb> [-o output.imdl]\n\n"
        "Options:\n"
        "  -o, --output <file>   Output file\n"
        "  -h, --help            Show help\n";
}

// 引数から入力ファイル名と出力ファイル名を取得する関数
static int AnalyzeOption(int argc, char* argv[], std::filesystem::path& input, std::filesystem::path& output)
{
    // cxxoptsで引数解析
    cxxopts::Options options("glTFToImdl");
    options.add_options()
        ("input", "Input model file (.glb)",
            cxxopts::value<std::string>())
        ("o,output", "Output file",
            cxxopts::value<std::string>())
        ("h,help", "Show help");
    options.parse_positional({ "input" });

    try
    {
        auto result = options.parse(argc, argv);

        // -h,--help 指定された
        if (result.count("help"))
        {
            Help();
            return 0;
        }

        // 入力ファイル名
        input = std::filesystem::path(result["input"].as<std::string>());

        // -o,-output 出力ファイル名
        if (result.count("output") == 0) {
            // 指定されていない場合は出力ファイル名は、入力ファイル名.mdlにする
            output = std::filesystem::path(input);
            output.replace_extension(".imdl");
        }
        else
        {
            // 指定された
            output = std::filesystem::path(result["output"].as<std::string>());
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << std::endl;
        Help();
        return 1;
    }

    return 0;
}

// DirectXのデバイスを作成する関数
static void CreateD3DDevice(ID3D11Device** device)
{
    D3D_FEATURE_LEVEL featureLevel;

    HRESULT hr = D3D11CreateDevice(
        nullptr,                    // アダプタ
        D3D_DRIVER_TYPE_HARDWARE,   // GPU使用
        nullptr,
        0,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        device,
        &featureLevel,
        nullptr
    );

    if (FAILED(hr))
    {
        // ハードウェアが無理ならWARP
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            0,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            device,
            &featureLevel,
            nullptr
        );
    }
}

// テクスチャタイプによる変換ファイルフォーマットを取得する関数
static DXGI_FORMAT GetFormat(TextureType type)
{
    switch (type)
    {
    case TextureType::BaseColor:
        return DXGI_FORMAT_BC7_UNORM_SRGB;

    case TextureType::Normal:
        return DXGI_FORMAT_BC5_UNORM;

    case TextureType::MetalRough:
        return DXGI_FORMAT_BC1_UNORM;

    case TextureType::Emissive:
        return DXGI_FORMAT_BC7_UNORM_SRGB;

    default:
        return DXGI_FORMAT_BC7_UNORM;
    }
}

// テクスチャデータをDDS形式にしてメモリに書き出す関数
static HRESULT ConvertToDDSMemory(
    ID3D11Device* device,
    const uint8_t* rgbaData,
    size_t width,
    size_t height,
    TextureType type,
    std::vector<uint8_t>& outDDS)
{
    HRESULT hr;

    // ----------------------------------
    // 1. ScratchImage 初期化
    // ----------------------------------
    ScratchImage scratch;

    hr = scratch.Initialize2D(
        DXGI_FORMAT_R8G8B8A8_UNORM,
        width,
        height,
        1,
        1);

    if (FAILED(hr))
        return hr;

    const Image* img = scratch.GetImage(0, 0, 0);
    uint8_t* pixels = scratch.GetPixels();

    for (size_t y = 0; y < height; ++y)
    {
        memcpy(pixels + y * img->rowPitch, rgbaData + y * width * 4, width * 4);
    }

    // ----------------------------------
    // 2. ミップ生成
    // ----------------------------------
    ScratchImage mipChain;

    hr = GenerateMipMaps(
        scratch.GetImages(),
        scratch.GetImageCount(),
        scratch.GetMetadata(),
        TEX_FILTER_FANT,
        0,
        mipChain);

    if (FAILED(hr))
        return hr;

    // ----------------------------------
    // 3. GPU圧縮
    // ----------------------------------
    ScratchImage compressed;

    DXGI_FORMAT format = GetFormat(type);
    if (type == TextureType::Normal)
    {
        hr = Compress(
            mipChain.GetImages(),
            mipChain.GetImageCount(),
            mipChain.GetMetadata(),
            DXGI_FORMAT_BC5_UNORM,
            TEX_COMPRESS_DEFAULT,
            TEX_THRESHOLD_DEFAULT,
            compressed);
    }
    else
    {
        hr = Compress(
            device,
            mipChain.GetImages(),
            mipChain.GetImageCount(),
            mipChain.GetMetadata(),
            format,
            TEX_COMPRESS_DEFAULT,
            0.5f,
            compressed);
    }

    if (FAILED(hr))
        return hr;

    // ----------------------------------
    // 4. メモリ内にDDS生成
    // ----------------------------------
    Blob ddsBlob;

    hr = SaveToDDSMemory(
        compressed.GetImages(),
        compressed.GetImageCount(),
        compressed.GetMetadata(),
        DDS_FLAGS_NONE,
        ddsBlob);

    if (FAILED(hr))
        return hr;

    // ----------------------------------
    // 5. vector にコピー
    // ----------------------------------
    outDDS.resize(ddsBlob.GetBufferSize());
    memcpy(outDDS.data(),
        ddsBlob.GetBufferPointer(),
        ddsBlob.GetBufferSize());

    return S_OK;
}

// テクスチャデータをDDSに変換してメモリに展開する関数
static const std::vector<uint8_t>& ConvertImageToDDSMemory(
    ID3D11Device* device,
    const tinygltf::Model& model,
    int texIndex,
    TextureType type
)
{
    // テクスチャキャッシュ
    using TextureKey = std::pair<int, TextureType>;
    static std::map<TextureKey, std::vector<uint8_t>> textureCache;

    int imageIndex = model.textures[texIndex].source;
    const auto& image = model.images[imageIndex];

    TextureKey key = { imageIndex, type };

    // すでにキャッシュ済み？
    auto it = textureCache.find(key);
    if (it != textureCache.end())
    {
        return it->second;
    }

    std::vector<uint8_t> dds;
    HRESULT hr = ConvertToDDSMemory(device, image.image.data(), image.width, image.height, type, dds);
    if (FAILED(hr))
    {
        char msg[256];
        sprintf_s(msg, "DDS conversion failed (imageIndex=%d, type=%d, hr=0x%08X)", imageIndex, (int)type, hr);
        throw std::runtime_error(msg);
    }

    // 成功したのでキャッシュへ保存
    return textureCache.emplace(key, std::move(dds)).first->second;
}

// テクスチャをDDSに変換して登録する関数
static int RegisterTexture(
    ID3D11Device* device,
    const tinygltf::Model& model,
    int texIndex,
    TextureType type,
    std::vector<TextureEntry>& textures,
    std::map<std::pair<int, TextureType>, int>& textureIndexMap
)
{
    int imageIndex = model.textures[texIndex].source;
    auto key = std::make_pair(imageIndex, type);

    // 既に登録済み？
    auto it = textureIndexMap.find(key);
    if (it != textureIndexMap.end())
        return it->second;

    // 未登録ならDDS生成
    const auto& dds = ConvertImageToDDSMemory(device, model, texIndex, type);

    int newIndex = (int)textures.size();

    textures.push_back({ type, dds });
    textureIndexMap[key] = newIndex;

    return newIndex;
}

// glTF のマテリアル情報から Material を生成して textures に登録
static MaterialInfo BuildMaterialFromGltf(
    ID3D11Device* device,
    const tinygltf::Model& model,
    int matIndex,
    std::vector<TextureEntry>& textures,
    std::map<std::pair<int, TextureType>, int>& textureIndexMap
)
{
    MaterialInfo m{};
    const auto& mat = model.materials[matIndex];
    const auto& pbr = mat.pbrMetallicRoughness;

    // BaseColor
    if (pbr.baseColorFactor.size() >= 3)
    {
        m.diffuseColor = {
            (float)pbr.baseColorFactor[0],
            (float)pbr.baseColorFactor[1],
            (float)pbr.baseColorFactor[2],
            (float)pbr.baseColorFactor[3],
        };
    }

    // Metallic
    m.metallicFactor = (float)pbr.metallicFactor;

    // Roughness
    m.roughnessFactor = (float)pbr.roughnessFactor;

    // EmissiveColor
    if (mat.emissiveFactor.size() >= 3)
    {
        m.emissiveColor = {
            (float)mat.emissiveFactor[0],
            (float)mat.emissiveFactor[1],
            (float)mat.emissiveFactor[2]
        };
    }

    // BaseColor Texture
    if (mat.pbrMetallicRoughness.baseColorTexture.index >= 0)
    {
        m.baseColorTexIndex = RegisterTexture(
            device, model, mat.pbrMetallicRoughness.baseColorTexture.index,
            TextureType::BaseColor, textures, textureIndexMap);
    }

    // NormalMap
    if (mat.normalTexture.index >= 0)
    {
        m.normalTexIndex = RegisterTexture(
            device, model, mat.normalTexture.index,
            TextureType::Normal, textures, textureIndexMap);
    }

    // MetallicRoughness
    if (mat.pbrMetallicRoughness.metallicRoughnessTexture.index >= 0)
    {
        m.metalRoughTexIndex = RegisterTexture(
            device, model, mat.pbrMetallicRoughness.metallicRoughnessTexture.index,
            TextureType::MetalRough, textures, textureIndexMap);
    }

    // Emissive
    if (mat.emissiveTexture.index >= 0)
    {
        m.emissiveTexIndex = RegisterTexture(
            device, model, mat.emissiveTexture.index,
            TextureType::Emissive, textures, textureIndexMap);
    }

    return m;
}

// 頂点データ作成関数
static VertexPositionNormalTextureTangent BuildVertex(
    size_t v,
    const uint8_t* posData, size_t posStride,
    const uint8_t* normalData, size_t normalStride,
    const uint8_t* uvData, size_t uvStride,
    const uint8_t* tangentData, size_t tangentStride,
    const MaterialInfo& mat
)
{
    VertexPositionNormalTextureTangent vert{};

    // 位置
    const float* p = reinterpret_cast<const float*>(posData + posStride * v);
    vert.position = { p[0], p[1], p[2] };

    // 法線
    if (normalData)
    {
        const float* n = reinterpret_cast<const float*>(normalData + normalStride * v);
        vert.normal = { n[0], n[1], n[2] };
    }

    // UV
    if (uvData)
    {
        const float* uv = reinterpret_cast<const float*>(uvData + uvStride * v);
        vert.texcoord = { uv[0], uv[1] };
    }

    // 接線
    if (tangentData)
    {
        const float* t = reinterpret_cast<const float*>(tangentData + tangentStride * v);
        vert.tangent = { t[0], t[1], t[2], t[3] };
    }

    return vert;
}

// メッシュ作成関数
static void BuildMeshFromGltf(
    const tinygltf::Model& model,
    const std::vector<MaterialInfo>& materials,
    std::vector<MeshInfo>& meshInfo,
    std::vector<VertexPositionNormalTextureTangent>& vertexBuffer,
    std::vector<uint32_t>& indexBuffer
)
{
    for (const auto& mesh : model.meshes)
    {
        for (const auto& primitive : mesh.primitives)
        {
            MeshInfo info{};
            info.startIndex = (uint32_t)indexBuffer.size();

            // マテリアルがない場合は０を指定
            info.materialIndex = (primitive.material >= 0) ? (primitive.material + 1) : 0;

            size_t vertexStart = vertexBuffer.size();

            // 位置データ
            int posIndex = primitive.attributes.at("POSITION");
            const auto& posAccessor = model.accessors[posIndex];
            const auto& posView = model.bufferViews[posAccessor.bufferView];
            const auto& posBuf = model.buffers[posView.buffer];

            size_t posStride = posAccessor.ByteStride(posView);
            if (posStride == 0) posStride = sizeof(float) * 3;
            const uint8_t* posData = posBuf.data.data() + posView.byteOffset + posAccessor.byteOffset;

            // 法線
            const uint8_t* normalData = nullptr;
            size_t normalStride = 0;
            if (primitive.attributes.count("NORMAL"))
            {
                int normalIndex = primitive.attributes.at("NORMAL");
                const auto& normalAcc = model.accessors[normalIndex];
                const auto& normalView = model.bufferViews[normalAcc.bufferView];
                const auto& normalBuf = model.buffers[normalView.buffer];
                normalStride = normalAcc.ByteStride(normalView);
                if (normalStride == 0) normalStride = sizeof(float) * 3;
                normalData = normalBuf.data.data() + normalView.byteOffset + normalAcc.byteOffset;
            }
            else
            {
                throw std::runtime_error("NORMAL attribute missing.");
            }

            // UV
            const uint8_t* uvData = nullptr;
            size_t uvStride = 0;
            if (primitive.attributes.count("TEXCOORD_0"))
            {
                int uvIndex = primitive.attributes.at("TEXCOORD_0");
                const auto& uvAcc = model.accessors[uvIndex];
                const auto& uvView = model.bufferViews[uvAcc.bufferView];
                const auto& uvBuf = model.buffers[uvView.buffer];
                uvStride = uvAcc.ByteStride(uvView);
                if (uvStride == 0) uvStride = sizeof(float) * 2;
                uvData = uvBuf.data.data() + uvView.byteOffset + uvAcc.byteOffset;
            }

            // 接線
            const uint8_t* tangentData = nullptr;
            size_t tangentStride = 0;
            if (primitive.attributes.count("TANGENT"))
            {
                int tangentIndex = primitive.attributes.at("TANGENT");
                const auto& tanAcc = model.accessors[tangentIndex];
                const auto& tanView = model.bufferViews[tanAcc.bufferView];
                const auto& tanBuf = model.buffers[tanView.buffer];
                tangentStride = tanAcc.ByteStride(tanView);
                if (tangentStride == 0) tangentStride = sizeof(float) * 4;
                tangentData = tanBuf.data.data() + tanView.byteOffset + tanAcc.byteOffset;
            }

            // 頂点作成
            const MaterialInfo& mat = materials[info.materialIndex];
            for (size_t v = 0; v < posAccessor.count; v++)
            {
                vertexBuffer.push_back(BuildVertex(v, posData, posStride, normalData, normalStride, uvData, uvStride, tangentData, tangentStride, mat));
            }

            // インデックス作成
            if (primitive.indices < 0) throw std::runtime_error("Primitive has no indices.");
            const auto& idxAcc = model.accessors[primitive.indices];
            const auto& idxView = model.bufferViews[idxAcc.bufferView];
            const auto& idxBuf = model.buffers[idxView.buffer];
            size_t stride = idxAcc.ByteStride(idxView);
            if (stride == 0)
            {
                switch (idxAcc.componentType)
                {
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  stride = 1; break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: stride = 2; break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:   stride = 4; break;
                }
            }
            const uint8_t* indexData = idxBuf.data.data() + idxView.byteOffset + idxAcc.byteOffset;

            for (size_t i = 0; i < idxAcc.count; i++)
            {
                const uint8_t* p = indexData + stride * i;
                uint32_t idx = 0;
                switch (idxAcc.componentType)
                {
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  idx = *reinterpret_cast<const uint8_t*>(p); break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: idx = *reinterpret_cast<const uint16_t*>(p); break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:   idx = *reinterpret_cast<const uint32_t*>(p); break;
                default: assert(false);
                }
                indexBuffer.push_back(static_cast<uint32_t>(vertexStart + idx));
            }

            info.primCount = static_cast<uint32_t>(idxAcc.count / 3);
            meshInfo.push_back(info);
        }
    }
}

// glTFファイルの情報取得関数
static int AnalyzeGltf(
    ID3D11Device* device,
    const std::filesystem::path& fname,
    std::vector<MaterialInfo>& materials,
    std::vector<std::string>& materialNames,
    std::vector<TextureEntry>& textures,
    std::map<std::pair<int, TextureType>, int>& textureIndexMap,
    std::vector<MeshInfo>& meshInfo,
    std::vector<VertexPositionNormalTextureTangent>& vertexBuffer,
    std::vector<uint32_t>& indexBuffer
)
{
    tinygltf::Model model;
    tinygltf::TinyGLTF loader;

    std::string err, warn;

    // glbファイルのオープン
    bool ret = loader.LoadBinaryFromFile(&model, &err, &warn, fname.string());

    if (!ret)
    {
        std::cout << "Failed to load glTF\n";
        return 1;
    }

    // ----- デフォルトマテリアル追加 ---- //
    MaterialInfo defaultMat;
    materials.push_back(defaultMat);
    materialNames.push_back("DefaultMaterial");

    // マテリアル登録
    for (size_t i = 0; i < model.materials.size(); i++)
    {
        materials.push_back(BuildMaterialFromGltf(device, model, (int)i, textures, textureIndexMap));
        materialNames.push_back(model.materials[i].name);
    }

    // メッシュ登録
    BuildMeshFromGltf(model, materials, meshInfo, vertexBuffer, indexBuffer);

    return 0;
}

// テクスチャデータ作成
static std::vector<uint8_t> BuildTextureChunk(const std::vector<TextureEntry>& textures)
{
    BinaryWriter writer;

    writer.WriteUInt32(static_cast<uint32_t>(textures.size()));

    for (const auto& tex : textures)
    {
        writer.WriteUInt32(static_cast<uint32_t>(tex.type));
        writer.WriteUInt32(static_cast<uint32_t>(tex.data.size()));
        writer.WriteBytes(tex.data.data(), tex.data.size());
    }

    return writer.GetBuffer();
}

// マテリアル情報のシリアライズ関数
inline void SerializeMaterial(BinaryWriter& writer, const MaterialInfo& m)
{
    writer.WriteFloat(m.diffuseColor.x);
    writer.WriteFloat(m.diffuseColor.y);
    writer.WriteFloat(m.diffuseColor.z);
    writer.WriteFloat(m.diffuseColor.w);

    writer.WriteFloat(m.metallicFactor);
    writer.WriteFloat(m.roughnessFactor);

    writer.WriteFloat(m.emissiveColor.x);
    writer.WriteFloat(m.emissiveColor.y);
    writer.WriteFloat(m.emissiveColor.z);

    writer.WriteInt32(m.baseColorTexIndex);
    writer.WriteInt32(m.normalTexIndex);
    writer.WriteInt32(m.metalRoughTexIndex);
    writer.WriteInt32(m.emissiveTexIndex);
}

// マテリアル情報データ作成
static std::vector<uint8_t> BuildMaterialChunk(const std::vector<MaterialInfo>& materials)
{
    BinaryWriter writer;

    writer.WriteUInt32(static_cast<uint32_t>(materials.size()));

    for (const auto& m : materials)
    {
        SerializeMaterial(writer, m);
    }

    return writer.GetBuffer();
}

// メッシュ情報のシリアライズ関数
inline void SerializeMesh(BinaryWriter& writer, const MeshInfo& m)
{
    writer.WriteUInt32(m.startIndex);
    writer.WriteUInt32(m.primCount);
    writer.WriteUInt32(m.materialIndex);
}

// メッシュ情報データ作成
static std::vector<uint8_t> BuildMeshChunk(const std::vector<MeshInfo>& meshes)
{
    BinaryWriter writer;

    writer.WriteUInt32(static_cast<uint32_t>(meshes.size()));

    for (const auto& m : meshes)
    {
        SerializeMesh(writer, m);
    }

    return writer.GetBuffer();
}

// 頂点データのシリアライズ関数
inline void SerializeVertex(BinaryWriter& writer, const VertexPositionNormalTextureTangent& v)
{
    writer.WriteFloat(v.position.x);
    writer.WriteFloat(v.position.y);
    writer.WriteFloat(v.position.z);

    writer.WriteFloat(v.normal.x);
    writer.WriteFloat(v.normal.y);
    writer.WriteFloat(v.normal.z);

    writer.WriteFloat(v.texcoord.x);
    writer.WriteFloat(v.texcoord.y);

    writer.WriteFloat(v.tangent.x);
    writer.WriteFloat(v.tangent.y);
    writer.WriteFloat(v.tangent.z);
    writer.WriteFloat(v.tangent.w);
}

// 頂点データ作成
static std::vector<uint8_t> BuildVertexChunk(
    const std::vector<VertexPositionNormalTextureTangent>& vertices)
{
    BinaryWriter writer;

    writer.WriteUInt32(static_cast<uint32_t>(vertices.size()));

    for (const auto& v : vertices)
    {
        SerializeVertex(writer, v);
    }

    return writer.GetBuffer();
}

// インデックスデータ作成
static std::vector<uint8_t> BuildIndexChunk(const std::vector<uint32_t>& indices)
{
    BinaryWriter writer;
    writer.WriteVector(indices);
    return writer.GetBuffer();
}

// ファイルへの出力関数
static int OutputMdl(const std::filesystem::path& path,
    std::vector<MaterialInfo>& materials,
    std::vector<MeshInfo>& meshInfo,
    std::vector<std::string>& materialNames,
    std::vector<TextureEntry>& textures,
    std::vector<VertexPositionNormalTextureTangent>& vertexBuffer,
    std::vector<uint32_t>& indexBuffer)
{
    // 出力ファイルオープン
    std::ofstream ofs(path.c_str(), std::ios::binary);

    if (!ofs.is_open())
    {
        std::wcout << "Could not open " << path.c_str() << std::endl;
        return 1;
    }

    // ----- Header ----- //
    FileHeader fileHeader{};
    fileHeader.magic = 'IMDL';
    fileHeader.version = 1;
    fileHeader.chunkCount = 5;

    ofs.write((char*)&fileHeader, sizeof(fileHeader));

    // ----- Texture ----- //
    WriteChunk(ofs, CHUNK_TEXTURE, BuildTextureChunk(textures));

    // ----- Material ----- //
    WriteChunk(ofs, CHUNK_MATERIAL, BuildMaterialChunk(materials));

    // ----- Mesh ----- //
    WriteChunk(ofs, CHUNK_MESH, BuildMeshChunk(meshInfo));

    // ----- Vertex ----- //
    WriteChunk(ofs, CHUNK_VERTEX, BuildVertexChunk(vertexBuffer));

    // ----- Index ----- //
    WriteChunk(ofs, CHUNK_INDEX, BuildIndexChunk(indexBuffer));

    return 0;
}

int wmain(int argc, wchar_t* wargv[])
{
    HRESULT hr = CoInitializeEx(nullptr, COINITBASE_MULTITHREADED);
    if (FAILED(hr))
        return 1;

    Microsoft::WRL::ComPtr<ID3D11Device> device;

    // DirectXのデバイスを作成（テクスチャ圧縮で使用）
    CreateD3DDevice(device.GetAddressOf());

    std::vector<std::string> args;
    std::vector<char*> argv;

    // 文字コードをUTF-8へ変換する
    for (int i = 0; i < argc; ++i)
    {
        args.push_back(WStringToUtf8(wargv[i]));
    }

    for (auto& s : args)
    {
        argv.push_back(s.data());
    }

    std::filesystem::path input, output;

    // 入力ファイル名と出力ファイル名を取得
    if (AnalyzeOption(argc, argv.data(), input, output)) return 1;

    // ----- 情報取得 ----- //

    std::vector<MaterialInfo> materials;
    std::vector<std::string> materialNames;
    std::vector<TextureEntry> textures;
    std::map<std::pair<int, TextureType>, int> textureIndexMap;
    std::vector<MeshInfo> meshInfo;
    std::vector<VertexPositionNormalTextureTangent> vertexBuffer;
    std::vector<uint32_t> indexBuffer;

    // glTFファイルの情報取得
    if (AnalyzeGltf(device.Get(),
        input,
        materials,
        materialNames,
        textures,
        textureIndexMap,
        meshInfo,
        vertexBuffer,
        indexBuffer)) return 1;


    // ----- 書き出し ----- //

    if (OutputMdl(output, materials, meshInfo, materialNames, textures, vertexBuffer, indexBuffer)) return 1;

    CoUninitialize();

    return 0;
}
