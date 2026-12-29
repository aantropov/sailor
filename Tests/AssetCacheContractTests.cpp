#include "Support/TaskTestApp.h"
#include "AssetRegistry/AssetCache.h"
#include "Core/FileRevision.h"
#include "Platform/AtomicFile.h"
#include "Platform/FileSystem.h"
#include "AssetRegistry/AssetScanSourceRevisionCache.h"
#include "AssetRegistry/Animation/AnimationAssetInfo.h"
#include "AssetRegistry/Animation/AnimationControllerAssetInfo.h"
#include "AssetRegistry/Audio/AudioAssetInfo.h"
#include "AssetRegistry/AssetInfo.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/FrameGraph/FrameGraphAssetInfo.h"
#include "AssetRegistry/Material/MaterialAssetInfo.h"
#include "AssetRegistry/Model/GeneratedModelAssetMetadata.h"
#include "AssetRegistry/Model/ModelAssetInfo.h"
#include "AssetRegistry/Prefab/PrefabAssetInfo.h"
#include "AssetRegistry/Shader/ShaderAssetInfo.h"
#include "AssetRegistry/Texture/TextureAssetInfo.h"
#include "AssetRegistry/Texture/TextureMipCache.h"
#include "AssetRegistry/Texture/TextureStreaming.h"
#include "AssetRegistry/World/WorldPrefabAssetInfo.h"
#include "Tasks/Scheduler.h"
#include "Support/TempDirectory.h"

#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <yaml-cpp/yaml.h>

namespace
{
	using namespace Sailor;
	using Tests::TempDirectory;

	class TestAssetCache final : public AssetCache
	{
	public:
		using CacheData = AssetCacheData;
		using CacheEntry = AssetCacheData::Entry;
		using AssetCache::SerializeAssetCachePayload;
		using AssetCache::Prune;
		using AssetCache::Remove;
		using AssetCache::Contains;
		using AssetCache::ShouldResetCacheFile;
		using AssetCache::ShouldWriteCacheFile;
		using AssetCache::TryDeserializeAssetCachePayload;
		using AssetCache::Update;
		using AssetCache::RestoreAssetImportTime;

		bool Update(
			const FileId& id,
			std::time_t assetImportTime,
			std::string_view sourcePath,
			const FileRevision& sourceRevision)
		{
			return AssetCache::Update(
				id,
				assetImportTime,
				sourcePath,
				sourceRevision,
				std::filesystem::path(sourcePath).filename().string() + ".asset",
				sourceRevision,
				"Sailor::AssetInfo");
		}
	};

	class LazyAssetInfoLoadingScope final
	{
	public:
		explicit LazyAssetInfoLoadingScope(bool bEnabled) :
			m_bPrevious(g_bUseLazyAssetInfoLoading)
		{
			g_bUseLazyAssetInfoLoading = bEnabled;
		}

		~LazyAssetInfoLoadingScope()
		{
			g_bUseLazyAssetInfoLoading = m_bPrevious;
		}

	private:
		bool m_bPrevious = false;
	};

	class TestAssetInfo final : public AssetInfo
	{
	public:
		void Configure(
			const FileId& fileId,
			const std::filesystem::path& sourcePath,
			const std::filesystem::path& metadataPath)
		{
			m_fileId = fileId;
			m_folder = sourcePath.parent_path().generic_string() + '/';
			m_assetFilename = sourcePath.filename().string();
			m_metaFilepath = metadataPath.string();
		}

		void SetProcessingTimes(std::time_t assetImportTime, std::time_t metadataLoadTime)
		{
			m_assetImportTime = assetImportTime;
			m_metaLoadTime = metadataLoadTime;
			Utils::TryGetFileRevision(GetAssetFilepath(), m_importedSourceRevision);
			Utils::TryGetFileRevision(GetMetaFilepath(), m_metadataRevision);
		}

		std::time_t GetRuntimeMetadataLoadTime() const
		{
			return m_metaLoadTime;
		}

		const FileRevision& GetMetadataRevision() const { return m_metadataRevision; }
		const FileRevision& GetImportedSourceRevision() const { return m_importedSourceRevision; }
		void SetWritable(bool bWritable) { m_bWritable = bWritable; }

		void SetPendingUpdate(bool bWasExpired)
		{
			m_bPendingUpdateNotification = true;
			m_bPendingWasExpired = bWasExpired;
		}

		bool SaveMetaFile() override
		{
			++m_numMetaSaves;
			return true;
		}

		YAML::Node Serialize() const override
		{
			if (m_bThrowOnSerialize)
			{
				throw std::runtime_error("Metadata serialization failed in the test fixture");
			}
			YAML::Node result(YAML::NodeType::Map);
			result["fileId"] = m_fileId;
			result["testValue"] = m_testValue;
			result["lateValue"] = 1;
			return result;
		}

		void Deserialize(const YAML::Node& inData) override
		{
			m_fileId = inData["fileId"].as<FileId>();
			m_testValue = inData["testValue"].as<int32_t>();
			(void)inData["lateValue"].as<int32_t>();
			std::function<void()> onDeserialize = std::move(m_onDeserialize);
			if (onDeserialize)
			{
				onDeserialize();
			}
		}

		uint32_t m_numMetaSaves = 0;
		int32_t m_testValue = 0;
		bool m_bThrowOnSerialize = false;
		std::function<void()> m_onDeserialize;

	protected:
		void CopyMetadata(const AssetInfo& source) override
		{
			AssetInfo::CopyMetadata(source);
			m_testValue = static_cast<const TestAssetInfo&>(source).m_testValue;
		}
	};

	class RecordingAssetListener final : public IAssetInfoHandlerListener
	{
	public:
		void OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired) override
		{
			m_events.Emplace(bWasExpired ? "update:true" : "update:false");
			if (bWasExpired && m_onExpiredUpdate)
			{
				m_onExpiredUpdate(assetInfo);
			}
		}

		void OnImportAsset(AssetInfoPtr assetInfo) override
		{
			m_events.Emplace("import");
			if (m_onImport)
			{
				m_onImport(assetInfo);
			}
		}

		Sailor::TVector<std::string> m_events;
		std::function<void(AssetInfoPtr)> m_onExpiredUpdate;
		std::function<void(AssetInfoPtr)> m_onImport;
	};

	class TestAssetInfoHandler final : public IAssetInfoHandler
	{
	public:
		void GetDefaultMeta(YAML::Node& outDefaultYaml) const override
		{
			outDefaultYaml = YAML::Node(YAML::NodeType::Map);
		}

		AssetInfoPtr LoadAssetInfo(
			const std::string& metaFilepath,
			const std::string&,
			EAssetMountKind,
			bool,
			bool,
			bool) const override
		{
			++m_numLoads;
			auto* info = new TestAssetInfo();
			const std::filesystem::path metadataPath(metaFilepath);
			std::filesystem::path sourcePath(metaFilepath);
			sourcePath.replace_extension();
			info->Configure(MakeTestFileId(), sourcePath, metadataPath);
			info->SetProcessingTimes(
				info->GetAssetLastModificationTime(),
				info->GetMetaLastModificationTime());
			info->SetPendingUpdate(true);
			std::function<void()> onLoad;
			onLoad.swap(m_onLoad);
			if (onLoad)
			{
				onLoad();
			}
			return info;
		}

		mutable uint32_t m_numLoads = 0;
		mutable std::function<void()> m_onLoad;
		mutable std::function<void()> m_onDeserialize;

	protected:
		AssetInfoPtr CreateAssetInfo() const override
		{
			auto* info = new TestAssetInfo();
			info->m_onDeserialize = std::move(m_onDeserialize);
			return info;
		}

	private:
		static FileId MakeTestFileId()
		{
			FileId result;
			result.Deserialize(YAML::Node("{ASSET-CACHE-IMPORT-CONTRACT}"));
			return result;
		}
	};

	class TargetedUpdateAssetInfo final : public AssetInfo
	{
	public:
		explicit TargetedUpdateAssetInfo(IAssetInfoHandler* handler) :
			m_handler(handler)
		{
		}

		YAML::Node Serialize() const override
		{
			YAML::Node result(YAML::NodeType::Map);
			result["fileId"] = m_fileId;
			result["filename"] = m_assetFilename;
			result["testValue"] = m_testValue;
			return result;
		}

		void Deserialize(const YAML::Node& inData) override
		{
			m_fileId = inData["fileId"].as<FileId>();
			m_assetFilename = inData["filename"].as<std::string>();
			m_testValue = inData["testValue"].as<int32_t>();
		}

		IAssetInfoHandler* GetHandler() override
		{
			return m_handler;
		}

		int32_t GetTestValue() const noexcept
		{
			return m_testValue;
		}

		void SetPendingExpiration(bool bExpired) { m_bPendingWasExpired = bExpired; }

	private:
		IAssetInfoHandler* m_handler = nullptr;
		int32_t m_testValue = 0;

		void CopyMetadata(const AssetInfo& source) override
		{
			AssetInfo::CopyMetadata(source);
			m_testValue = static_cast<const TargetedUpdateAssetInfo&>(source).m_testValue;
		}
	};

	class TargetedUpdateAssetInfoHandler final : public IAssetInfoHandler
	{
	public:
		void GetDefaultMeta(YAML::Node& outDefaultYaml) const override
		{
			outDefaultYaml = YAML::Node(YAML::NodeType::Map);
		}

		AssetInfoPtr LoadAssetInfo(const std::string& path, const std::string& virtualPath,
			EAssetMountKind kind, bool bWritable, bool bNotify, bool bCache) const override
		{
			auto* info = static_cast<TargetedUpdateAssetInfo*>(
				IAssetInfoHandler::LoadAssetInfo(path, virtualPath, kind, bWritable, bNotify, bCache));
			if (info != nullptr && m_registry != nullptr)
			{
				// Standalone registry fixtures do not install an App singleton.
				info->SetPendingExpiration(m_registry->IsAssetExpired(info));
			}
			return info;
		}

		AssetRegistry* m_registry = nullptr;

	protected:
		AssetInfoPtr CreateAssetInfo() const override
		{
			return new TargetedUpdateAssetInfo(
				const_cast<TargetedUpdateAssetInfoHandler*>(this));
		}
	};

	class RecordingTargetedUpdateListener final : public IAssetInfoHandlerListener
	{
	public:
		void OnUpdateAssetInfo(
			AssetInfoPtr assetInfo,
			bool bWasExpired) override
		{
			m_updatedFileIds.Emplace(assetInfo->GetFileId());
			m_expirationFlags.Emplace(bWasExpired);
			if (m_onUpdate)
			{
				m_onUpdate(assetInfo, bWasExpired);
			}
		}

		void OnImportAsset(AssetInfoPtr) override
		{
		}

		void Clear()
		{
			m_updatedFileIds.Clear();
			m_expirationFlags.Clear();
		}

		Sailor::TVector<FileId> m_updatedFileIds;
		Sailor::TVector<bool> m_expirationFlags;
		std::function<void(AssetInfoPtr, bool)> m_onUpdate;
	};

	class TestMainThreadTask final : public Tasks::ITask
	{
	public:
		explicit TestMainThreadTask(std::function<void()> callback) :
			ITask("Asset cache pre-commit metadata mutation"_h, EThreadType::Main),
			m_callback(std::move(callback))
		{
		}

		void Execute() override
		{
			m_state |= StateMask::IsStartedBit;
			if (m_callback)
			{
				m_callback();
			}
			m_state |= StateMask::IsFinishedBit;
		}

	private:
		std::function<void()> m_callback;
	};

	class ScanContentListener final : public IAssetRegistryContentListener
	{
	public:
		void OnAssetScanStarted() override { m_onStarted(); }
		Tasks::TaskPtr<bool> OnAssetScanFinished() override { return m_onFinished(); }
		Tasks::TaskPtr<bool> OnEffectiveContentChanged(const std::string&) override
		{
			return Tasks::TaskPtr<bool>::Make(true);
		}
		std::function<void()> m_onStarted;
		std::function<Tasks::TaskPtr<bool>()> m_onFinished;
	};

	void Require(bool condition, std::string_view message)
	{
		if (!condition)
		{
			throw std::runtime_error(std::string(message));
		}
	}

	FileId MakeFileId(const std::string& value)
	{
		FileId result;
		result.Deserialize(YAML::Node(value));
		return result;
	}

	void TestTextureMipCache()
	{
		using namespace TextureStreaming;
		TempDirectory directory("texture-mips");
		MipCache cache{ directory.Path("terrain.mips"), 123, false };
		Image image;
		image.m_width = 513;
		image.m_height = 3;
		image.m_mipLevels = 10;
		image.m_pixels.Resize(513u * 3u * 4u);
		for (size_t i = 0; i < image.m_pixels.Num(); i += 4u)
		{
			image.m_pixels[i] = 42;
			image.m_pixels[i + 1u] = 128;
			image.m_pixels[i + 2u] = 255;
			image.m_pixels[i + 3u] = 0;
		}
		Require(!cache.Read(NoMip, image) && cache.Prepare(NoMip, image), "cold texture preview must build");
		Require(image.m_mip == 2 && image.m_pixels.Num() == 128u * 4u, "NPOT preview must fit in the preview size");
		Require(image.m_pixels[0] == 42 && image.m_pixels[2] == 255 && image.m_pixels[3] == 0,
			"packed data channels must survive zero alpha");
		Image warm;
		Require(cache.Read(NoMip, warm) && warm.m_pixels == image.m_pixels && warm.m_width == 513 && warm.m_height == 3,
			"warm preview must preserve source extent and pixels");
		cache.m_previewSize = 32u;
		Require(cache.Read(NoMip, warm) && warm.m_mip == 4 && warm.m_pixels.Num() == 32u * 4u,
			"smaller preview budgets must reuse the same cached mip chain");
		Require(cache.Read(1, warm) && warm.m_pixels.Num() == 256u * 4u && cache.Read(9, warm) &&
			warm.m_pixels.Num() == 4u && !cache.Read(10, warm) && !cache.Read(0, warm),
			"mip reads must select just one level within the derived tail");
		cache.m_srgb = true;
		Require(!cache.Read(1, warm), "a different color space must invalidate derived pixels");
		cache.m_srgb = false;
		cache.m_revision++;
		Require(!cache.Read(1, warm), "old source revisions must miss");
		cache.m_revision--;
		{
			std::fstream file(cache.m_path, std::ios::binary | std::ios::in | std::ios::out);
			file.seekp(-1, std::ios::end);
			file.put(1);
		}
		Require(!cache.Read(9, warm) && cache.Read(1, warm), "only the requested level must be read and verified");
		{
			std::fstream file(cache.m_path, std::ios::binary | std::ios::in | std::ios::out);
			file.seekp(12);
			file.put(0);
		}
		Require(!cache.Read(1, warm), "corrupted source dimensions must invalidate the cache even if derived sizes agree");
		std::filesystem::resize_file(cache.m_path, 17);
		Require(!cache.Read(1, warm), "truncated cache must not publish pixels");

		// A regular file in the parent path makes the cache unwritable on every OS.
		cache.m_path /= "unwritable.mips";
		cache.m_srgb = true;
		Image albedo{ { 0, 0, 0, 0, 255, 255, 255, 255 }, 2, 1, 2, 0 };
		Require(cache.Prepare(1u, albedo) && !cache.Read(1u, warm) && albedo.m_pixels.Num() == 4 &&
			albedo.m_pixels[0] >= 187 && albedo.m_pixels[0] <= 189 &&
			albedo.m_pixels[3] >= 127 && albedo.m_pixels[3] <= 128,
			"failed cache writes must preserve linear-light sRGB filtering with independent alpha");
	}

	void TestCookedTextureTail()
	{
		using namespace TextureStreaming;
		TempDirectory directory("texture-astc");
		const auto source = directory.Path("cooked");
		std::filesystem::create_directory(source);
		const auto path = source / "road.ktx2";
		// 9x5, 4x2, 2x1 and 1x1. The last three each occupy a full block.
		std::string data(368, char{});
		std::memcpy(data.data(), "\xabKTX 20\xbb\r\n\x1a\n", 12);
		auto set = [&](size_t at, auto value)
		{
			std::memcpy(data.data() + at, &value, sizeof(value));
		};
		set(12, 158u);
		set(16, 1u);
		set(20, 9u);
		set(24, 5u);
		set(36, 1u);
		set(40, 4u);
		const uint64_t offsets[]{ 272, 256, 240, 224 };
		for (size_t i = 0; i < 4; ++i)
		{
			const uint64_t size = i ? 16 : 96;
			set(80 + 24 * i, offsets[i]);
			set(88 + 24 * i, size);
			set(96 + 24 * i, size);
			std::memset(data.data() + offsets[i], static_cast<int>(i + 1), size);
		}
		auto save = [&]()
		{
			std::ofstream file(path, std::ios::binary);
			file.write(data.data(), data.size());
		};
		save();
		Image image;
		Require(ReadAstc4x4(path, true, NoMip, 4, image) && image.m_width == 9 && image.m_height == 5 &&
			image.m_format == RHI::ETextureFormat::ASTC_4x4_SRGB_BLOCK && image.m_mip == 1 &&
			image.m_pixels.Num() == 48 && image.m_pixels[0] == 4 && image.m_pixels[47] == 2,
			"a preview must contain the smaller compressed mips and preserve the original extent");
		Require(ReadAstc4x4(path, true, 0, 4, image) && image.m_pixels.Num() == 144 && image.m_pixels[143] == 1 &&
			ReadAstc4x4(path, true, 3, 4, image) && image.m_pixels.Num() == 16,
			"the same file must support both full resolution and a single compressed block");
		Require(!ReadAstc4x4(path, false, 0, 4, image) && !ReadAstc4x4(path, true, 4, 4, image),
			"mismatched color space or invalid level must fail");
		std::string diagnostic;
		const auto bundle = directory.Path("TextureMips.bundle");
		Require(FileSystem::WriteZipArchive(source, bundle, FileSystem::EArchiveCompression::Stored, diagnostic), diagnostic);
		auto mount = FileSystem::MountZipArchive(directory.Path("Bundles/TextureMips"), bundle, diagnostic);
		Require(bool(mount), diagnostic);
		const auto archived = mount->GetRoot() / path.filename();
		Require(!std::filesystem::exists(archived) && ReadAstc4x4(archived, true, NoMip, 4, image) &&
			image.m_mip == 1 && image.m_pixels.Num() == 48 && image.m_pixels[47] == 2 &&
			ReadAstc4x4(archived, true, 0, 4, image) && image.m_pixels.Num() == 144 && image.m_pixels[143] == 1,
			"the player must read both preview and full ASTC levels directly from the mounted archive");
		set(12, 157u);
		save();
		Require(ReadAstc4x4(path, false, 1, 4, image) && image.m_format == RHI::ETextureFormat::ASTC_4x4_UNORM_BLOCK,
			"linear material data must keep a linear sampler");
		set(104, uint64_t(272));
		save();
		Require(!ReadAstc4x4(path, false, 0, 4, image), "overlapping levels must fail");
		set(104, offsets[1]);
		data.pop_back();
		save();
		Require(!ReadAstc4x4(path, false, 3, 4, image), "a truncated texture cannot be published");
	}

	void TestTextureBudget()
	{
		using namespace TextureStreaming;
		constexpr uint64_t MiB = 1u << 20u;
		Stats stats{};
		stats.m_budgetBytes = 512u * MiB;
		stats.m_pinnedBytes = 80u * MiB;
		stats.m_residentBytes = 304u * MiB;
		double nextRecovery = 0.0;
		UpdateBudget(stats, 0.0, nextRecovery, false);
		Require(stats.m_effectiveBudgetBytes == 512u * MiB, "use the entire budget until a memory warning");
		UpdateBudget(stats, 2.0, nextRecovery, true);
		Require(stats.m_effectiveBudgetBytes == 320u * MiB, "use resident and pinned bytes for pressure relief");
		UpdateBudget(stats, 12.0, nextRecovery, false);
		Require(stats.m_effectiveBudgetBytes == 320u * MiB, "a short lull must not refill the entire cache");
		UpdateBudget(stats, 22.0, nextRecovery, false);
		Require(stats.m_effectiveBudgetBytes == 336u * MiB, "capacity must recover gradually");
		UpdateBudget(stats, 23.0, nextRecovery, true);
		UpdateBudget(stats, 24.0, nextRecovery, true);
		Require(stats.m_memoryWarnings == 3u && stats.m_effectiveBudgetBytes == 256u * MiB,
			"repeated warnings must postpone recovery and preserve the preview budget");
		for (int i = 0; i < 20; ++i)
		{
			UpdateBudget(stats, 44.0 + 5.0 * i, nextRecovery, false);
		}
		Require(stats.m_effectiveBudgetBytes == stats.m_budgetBytes, "recovery must stop at the configured budget");
		Stats phone{};
		phone.m_budgetBytes = 512 * MiB;
		phone.m_pinnedBytes = 86 * MiB;
		phone.m_residentBytes = 424 * MiB;
		double retry = 0.0;
		UpdateBudget(phone, 0., retry, false, 820 * MiB);
		Require(phone.m_effectiveBudgetBytes == phone.m_budgetBytes, "healthy phone keeps configured texture capacity");
		UpdateBudget(phone, 1., retry, false, 128 * MiB);
		Require(phone.m_effectiveBudgetBytes == 254 * MiB && !phone.m_memoryWarnings,
			"protect the process before a system memory warning");
		UpdateBudget(phone, 1.05, retry, false, 128 * MiB);
		Require(phone.m_effectiveBudgetBytes == 254 * MiB, "do not count a deficit twice while demotions are pending");
		phone.m_residentBytes = 168 * MiB;
		UpdateBudget(phone, 31., retry, false, 405 * MiB);
		Require(phone.m_effectiveBudgetBytes == 254 * MiB, "a timer alone cannot refill a pressured process");
		UpdateBudget(phone, 32., retry, false, 520 * MiB);
		Require(phone.m_effectiveBudgetBytes == 270 * MiB, "recover slowly when real capacity returns");
		UpdateBudget(phone, 33., retry, true, 0);
		Require(phone.m_effectiveBudgetBytes == 134 * MiB && phone.m_memoryWarnings == 1,
			"keep a preview allowance without raising a tight process cap on a warning");
		phone.m_budgetBytes = 96 * MiB;
		UpdateBudget(phone, 36., retry, false, 0);
		Require(phone.m_effectiveBudgetBytes == phone.m_budgetBytes, "the preview floor must respect a smaller configured budget");
		State visible{ 1, 1024, 1024, 0, 850 * MiB, 1024 };
		State recent{ 2, 512, 512, 0, 80 * MiB, 0, 9.5 };
		State old{ 3, 512, 512, 0, 80 * MiB, 0, 1.0 };
		old.m_bCanEvict = true;
		TVector<State*> states{ &visible, &recent, &old };
		bool trimming = false;
		Plan(states, 1024 * MiB, 128 * MiB, 10.0, trimming);
		Require(!trimming && old.m_targetMip == 0, "keep unused images under budget");
		trimming = true;
		Plan(states, 1024 * MiB, 128 * MiB, 10.0, trimming, true);
		Require(!trimming && old.m_targetMip == 0, "returning under budget must stop mobile eviction");
		State detail{ 6, 2048, 2048, 3, MiB, 2048 };
		State cached{ 7, 512, 512, 0, MiB, 0, 1.0 };
		cached.m_bCanEvict = true;
		TVector<State*> mobile{ &cached, &detail };
		Plan(mobile, 3 * MiB, 0, 10.0, trimming, true);
		Require(cached.m_targetMip != NoMip, "a possible refinement must not evict cached images while under budget");
		Plan(mobile, MiB, 0, 10.0, trimming, true);
		Require(cached.m_targetMip == NoMip && detail.m_targetMip != NoMip,
			"resident pressure must evict the unreferenced image before a visible one");
		State compressed{};
		compressed.m_width = compressed.m_height = 1024;
		compressed.m_format = RHI::ETextureFormat::ASTC_4x4_UNORM_BLOCK;
		Require(compressed.Bytes(0) == 1400832u && compressed.Bytes(8) == 4096u,
			"the plan must account for compressed block tails, including driver alignment");
		// A 256 MiB iOS pressure budget has about 172 MiB left after pinned
		// assets. A single new 4K request must not flush a 64 MiB band.
		State buildings[9]{};
		TVector<State*> street;
		for (uint32_t index = 0; index < 9; ++index)
		{
			auto& image = buildings[index];
			image.m_slot = index + 1;
			image.m_width = image.m_height = image.m_pixels = 4096;
			image.m_format = RHI::ETextureFormat::ASTC_4x4_SRGB_BLOCK;
			const uint32_t level = index < 7 ? 0u : 1u;
			image.SetResident(level, image.Bytes(level));
			street.Add(&image);
		}
		Plan(street, 172u * MiB, 64u * MiB, 11.0, trimming, true);
		for (const auto* image : street)
		{
			Require(image->m_targetMip == image->m_residentMip,
				"unaffordable upgrades must not replace visible resident detail with a lower mip");
		}
		Plan(street, 180u * MiB, 64u * MiB, 12.0, trimming, true);
		Require(buildings[7].m_targetMip + buildings[8].m_targetMip == 1u,
			"only one further 4K image fits when the mobile budget recovers");
		Plan(street, 172u * MiB, 64u * MiB, 13.0, trimming, true);
		Require(buildings[7].m_targetMip == 1u && buildings[8].m_targetMip == 1u,
			"returning demand must not create a new demotion cycle");
		State cold{ 4, 512, 512, 0, 100 * MiB, 0, 0.5 };
		cold.m_bCanEvict = true;
		states.Add(&cold);
		Plan(states, 1024 * MiB, 128 * MiB, 10.0, trimming);
		Require(trimming && cold.m_targetMip == NoMip && old.m_targetMip == NoMip &&
			recent.m_targetMip != NoMip && visible.m_targetMip == 0,
			"trim cold images to the absolute low watermark and keep recent images usable");
		Plan(states, 1024 * MiB, 0, 10.0, trimming);
		Require(cold.m_targetMip == NoMip && old.m_targetMip == 0, "zero hysteresis must stop at the budget");
		cold.m_bCanEvict = false;
		Plan(states, 1024 * MiB, 128 * MiB, 10.0, trimming);
		Require(cold.m_targetMip == PreviewMip(cold.m_width) && old.m_targetMip == NoMip,
			"only cache-owned textures may lose their last mip after leaving the camera");
		TVector<State*> retained{ &cold };
		Plan(retained, 1, 0, 10.0, trimming);
		Require(cold.m_targetMip == cold.MipForSize(1), "an impossible budget must still preserve real texels");
		State smallPreview{ 8, 1024, 1024, 5, 0, 0, 1.0 };
		State largePreview{ 9, 1024, 1024, 3, 0, 128 };
		TVector<State*> previews{ &smallPreview, &largePreview };
		const auto tight = smallPreview.Bytes(5) + largePreview.Bytes(4);
		Plan(previews, tight, 0, 10.0, trimming);
		Require(smallPreview.m_targetMip == 5 && largePreview.m_targetMip == 4,
			"a 32px tail must survive when reducing a 128px preview to 64px is sufficient");
		largePreview.SetResident(4, largePreview.Bytes(4));
		Plan(previews, tight, 0, 10.1, trimming);
		Require(smallPreview.m_targetMip == 5 && largePreview.m_targetMip == 4, "repeated sampling must not erode the smaller tail");
		State mip{ 5, 2048, 512, 4, 0, 1800 };
		TVector<State*> one{ &mip };
		Plan(one, 16 * MiB, MiB, 11.0, trimming);
		Require(mip.m_targetMip == 0 && mip.NextMip() == 3, "promotions must move one level at a time");
		mip.m_residentMip = NoMip;
		Require(mip.NextMip() == 4, "a newly loaded texture must start at the preview");
		mip.m_residentMip = 0;
		Plan(one, MiB, MiB / 4u, 12.0, trimming);
		Require(mip.m_targetMip > 0 && mip.m_targetMip != NoMip && mip.Bytes(mip.m_targetMip) <= 3 * MiB / 4u,
			"overcommitted visible images must lose detail before losing the slot");
		State preview{ 6, 1024, 1024, 3, 0, 16 };
		one.Add(&preview);
		Plan(one, MiB, 0, 13.0, trimming);
		Require(preview.m_targetMip == 3 && mip.m_targetMip > 0,
			"visible previews must survive pressure while larger surfaces can still give up detail");
		State padded{ 7, 512, 512 };
		padded.SetResident(0u, 2 * MiB);
		padded.SetResident(1u, MiB / 2);
		padded.m_pixels = 512;
		TVector<State*> paddedOnly{ &padded };
		Plan(paddedOnly, 3 * MiB / 2, 0, 14.0, trimming);
		Require(padded.m_targetMip == 1, "known driver padding must prevent a repeated upgrade after a downgrade");
		Plan(paddedOnly, 3 * MiB, 3 * MiB / 2, 15.0, trimming);
		Require(!trimming && padded.m_targetMip == 0, "reaching the low watermark must restore use of the hysteresis band");

		State packaged{ 1, 512, 512, 0, 2 * MiB, 512 };
		packaged.m_lastMip = 3;
		states = { &packaged };
		Plan(states, 1, 0, 15.0, trimming);
		Require(packaged.m_targetMip == 3 && packaged.NextMip() == 3,
			"trimming cannot address a mip absent from a finite package");
		packaged.m_lastMip = 0;
		packaged.m_pixels = 0;
		Plan(states, 1, 0, 20.0, trimming);
		Require(packaged.m_targetMip == 0, "a single-level image has no further mip to shed");
		packaged.m_bCanEvict = true;
		Plan(states, 1, 0, 21.0, trimming);
		Require(packaged.m_targetMip == NoMip, "unused unreferenced images can be evicted even without mips");
	}

	void TestTemporaryDirectoriesHaveIndependentOwnership()
	{
		TempDirectory first("directory-ownership");
		const auto marker = first.Path("keep.txt");
		{
			std::ofstream stream(marker);
			stream << "first fixture";
		}
		std::filesystem::path secondPath;
		{
			TempDirectory second("directory-ownership");
			secondPath = second.Get();
			Require(first.Get() != secondPath && std::filesystem::is_directory(secondPath) &&
				std::filesystem::is_regular_file(marker),
				"fixtures with the same label must own distinct directories");
		}
		Require(!std::filesystem::exists(secondPath) && std::filesystem::is_regular_file(marker),
			"fixture cleanup must remove only the directory it created");

		struct FixtureFailure {};
		std::filesystem::path failedPath;
		try
		{
			TempDirectory failed("directory-ownership");
			failedPath = failed.Get();
			std::ofstream stream(failed.Path("keep.txt"));
			stream << "failed fixture";
			Require(static_cast<bool>(stream), "the failing fixture must create its own same-named file");
			throw FixtureFailure{};
		}
		catch (const FixtureFailure&)
		{
		}
		std::ifstream survivingFile(marker);
		std::string text;
		std::getline(survivingFile, text);
		Require(!failedPath.empty() && !std::filesystem::exists(failedPath) && text == "first fixture",
			"exception cleanup must remove the failed fixture without changing another owner's file");
		std::cout << "Temporary directory ownership: first=" << first.Get() << " unwound=" << failedPath << '\n';
	}

	void TestNewFileIdsUseCrossPlatformGuidFormatting()
	{
		const FileId braced = MakeFileId("{7810180E-F1BB-4C88-9C9B-28ED9B086974}");
		const FileId plain = MakeFileId("7810180E-F1BB-4C88-9C9B-28ED9B086974");
		const FileId lowercase = MakeFileId("7810180e-f1bb-4c88-9c9b-28ed9b086974");
		Require(braced == plain && plain == lowercase,
			"Windows and macOS GUID spellings must resolve to the same FileId");
		Require(braced.ToString() == "7810180E-F1BB-4C88-9C9B-28ED9B086974",
			"deserialized GUID FileIds must use uppercase unbraced canonical form");
		Require(braced.Serialize().as<std::string>() == plain.ToString(),
			"serialized GUID FileIds must remain portable across platforms");
		Require(MakeFileId("{ASSET-CACHE-SYMBOLIC}").ToString() ==
			"{ASSET-CACHE-SYMBOLIC}",
			"non-GUID symbolic FileIds must remain unchanged");
		Require(MakeFileId("7810180E-F1BB-4C88-9C9B-INVALID-GUID").ToString() ==
			"7810180E-F1BB-4C88-9C9B-INVALID-GUID",
			"malformed GUID-like FileIds must remain unchanged");

		const std::string generated = FileId::CreateNewFileId().ToString();
		Require(generated.size() == 36 && generated.front() != '{' && generated.back() != '}',
			"new FileIds must use the same unbraced GUID representation on every platform");
	}

	FileRevision MakeRevision(int64_t modificationTimeNanoseconds = 123456789)
	{
		FileRevision result;
		result.m_modificationTimeNanoseconds = modificationTimeNanoseconds;
		result.m_bIsValid = true;
		return result;
	}

	template<typename TAssetInfo>
	void RequireSerializedAssetInfoType(const std::string& expectedType)
	{
		const TAssetInfo assetInfo;
		const YAML::Node metadata = assetInfo.Serialize();
		Require(metadata.IsMap(), expectedType + " metadata must serialize as a map");
		Require(metadata["assetInfoType"].IsScalar(),
			expectedType + " metadata must contain a scalar assetInfoType");
		Require(metadata["assetInfoType"].as<std::string>() == expectedType,
			expectedType + " metadata must preserve its concrete reflected type");
	}

	void TestEveryAssetInfoSerializerWritesItsConcreteType()
	{
		RequireSerializedAssetInfoType<AssetInfo>("Sailor::AssetInfo");
		RequireSerializedAssetInfoType<AnimationAssetInfo>("Sailor::AnimationAssetInfo");
		RequireSerializedAssetInfoType<AnimationControllerAssetInfo>("Sailor::AnimationControllerAssetInfo");
		RequireSerializedAssetInfoType<AnimationSetAssetInfo>("Sailor::AnimationSetAssetInfo");
		RequireSerializedAssetInfoType<FrameGraphAssetInfo>("Sailor::FrameGraphAssetInfo");
		RequireSerializedAssetInfoType<MaterialAssetInfo>("Sailor::MaterialAssetInfo");
		RequireSerializedAssetInfoType<ModelAssetInfo>("Sailor::ModelAssetInfo");
		RequireSerializedAssetInfoType<PrefabAssetInfo>("Sailor::PrefabAssetInfo");
		RequireSerializedAssetInfoType<ShaderAssetInfo>("Sailor::ShaderAssetInfo");
		RequireSerializedAssetInfoType<TextureAssetInfo>("Sailor::TextureAssetInfo");
		RequireSerializedAssetInfoType<WorldPrefabAssetInfo>("Sailor::WorldPrefabAssetInfo");
	}

	void TestGeneratedGlbMetadataUsesTypedDefaults()
	{
		const FileId textureId = MakeFileId("{GENERATED-GLB-TEXTURE}");
		const YAML::Node texture = GeneratedModelAssetMetadata::CreateTexture(
			textureId,
			"Character.glb",
			7,
			false,
			RHI::ETextureFormat::R8G8B8A8_UNORM,
			RHI::ETextureClamping::Clamp,
			RHI::ETextureFiltration::Nearest,
			true);
		Require(texture["assetInfoType"].as<std::string>() == "Sailor::TextureAssetInfo",
			"generated GLB textures must declare TextureAssetInfo");
		Require(texture["fileId"].as<FileId>() == textureId,
			"generated GLB textures must preserve their generated FileId");
		Require(texture["filename"].as<std::string>() == "Character.glb" &&
			texture["glbTextureIndex"].as<uint32_t>() == 7,
			"generated GLB textures must reference the source model and embedded texture");
		Require(!texture["bShouldGenerateMips"].as<bool>() &&
			texture["bShouldKeepCpuBuffers"].as<bool>(),
			"generated GLB textures must preserve importer options");
		Require(texture["bShouldSupportStorageBinding"].IsDefined() &&
			texture["reduction"].IsDefined(),
			"generated GLB textures must retain every typed default field");

		const FileId animationId = MakeFileId("{GENERATED-GLB-ANIMATION}");
		const YAML::Node animation = GeneratedModelAssetMetadata::CreateAnimation(
			animationId,
			"Character.glb",
			3,
			2);
		Require(animation["assetInfoType"].as<std::string>() == "Sailor::AnimationAssetInfo",
			"generated GLB animations must declare AnimationAssetInfo");
		Require(animation["fileId"].as<FileId>() == animationId,
			"generated GLB animations must preserve their generated FileId");
		Require(animation["filename"].as<std::string>() == "Character.glb" &&
			animation["animationIndex"].as<uint32_t>() == 3 &&
			animation["skinIndex"].as<uint32_t>() == 2,
			"generated GLB animations must preserve every generated field");
	}

	TestAssetCache::CacheData MakeCache(
		const std::string& fileIdValue,
		const std::string& sourcePath,
		std::time_t assetImportTime)
	{
		TestAssetCache::CacheData result;
		const FileId fileId = MakeFileId(fileIdValue);
		TestAssetCache::CacheEntry entry;
		entry.m_fileId = fileId;
		entry.m_assetImportTime = assetImportTime;
		entry.m_sourcePath = sourcePath;
		entry.m_sourceRevision = MakeRevision();
		entry.m_metadataFilename =
			std::filesystem::path(sourcePath).filename().string() + ".asset";
		entry.m_metadataRevision = MakeRevision();
		entry.m_assetInfoType = "Sailor::AssetInfo";
		result.m_assets.Insert(fileId, std::move(entry));
		return result;
	}

	void WriteFile(const std::filesystem::path& path, std::string_view content)
	{
		std::filesystem::create_directories(path.parent_path());
		std::ofstream stream(path, std::ios::binary);
		stream << content;
	}

	std::string ReadFile(const std::filesystem::path& path)
	{
		std::ifstream stream(path, std::ios::binary);
		Require(stream.is_open(), "the fixture file must be readable");
		const std::string contents((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
		Require(!stream.bad(), "the complete fixture file must be read");
		return contents;
	}

	void RewriteFileWithNewRevision(
		const std::filesystem::path& path,
		std::string_view content)
	{
		const std::filesystem::file_time_type previousWriteTime =
			std::filesystem::last_write_time(path);
		WriteFile(path, content);
		std::error_code timestampError;
		std::filesystem::last_write_time(
			path,
			previousWriteTime + std::chrono::seconds(2),
			timestampError);
		Require(
			!timestampError,
			"the targeted update fixture must advance the file revision");
	}

	void TestMetadataSavePublishesCompleteState()
	{
		TempDirectory directory("metadata-save");
		const auto sourcePath = directory.Path("Content/Ship.raw");
		const auto metadataPath = directory.Path("Content/Ship.raw.asset");
		WriteFile(sourcePath, "source");
		WriteFile(metadataPath, "previous metadata");
		std::filesystem::last_write_time(metadataPath,
			std::filesystem::last_write_time(metadataPath) - std::chrono::hours(1));
		TestAssetInfo info;
		info.Configure(MakeFileId("{METADATA-SAVE}"), sourcePath, metadataPath);
		info.SetProcessingTimes(11, 13);
		info.m_testValue = 42;
		const FileRevision previousMetadata = info.GetMetadataRevision();
		const FileRevision importedSource = info.GetImportedSourceRevision();

		Require(info.AssetInfo::SaveMetaFile(), "saving complete metadata must report success");
		TestAssetInfo restored;
		restored.Deserialize(YAML::Load(ReadFile(metadataPath)));
		Require(restored.GetFileId() == info.GetFileId() && restored.m_testValue == 42,
			"saved metadata must round-trip its identity and values");
		FileRevision savedRevision;
		Require(Utils::TryGetFileRevision(metadataPath.string(), savedRevision) &&
			info.GetMetadataRevision() == savedRevision && savedRevision != previousMetadata && !info.IsMetaExpired(),
			"successful save must acknowledge the newly published metadata revision");
		Require(info.GetRuntimeMetadataLoadTime() == info.GetMetaLastModificationTime() &&
			info.GetRuntimeMetadataLoadTime() != 13 && info.GetAssetImportTime() == 11 &&
			info.GetImportedSourceRevision() == importedSource,
			"metadata save must update its load time without acknowledging source processing");
	}

	void TestMetadataSerializationFailurePreservesTheFile()
	{
		TempDirectory directory("metadata-serialization-failure");
		const auto sourcePath = directory.Path("Content/Ship.raw");
		const auto metadataPath = directory.Path("Content/Ship.raw.asset");
		WriteFile(sourcePath, "source");
		TestAssetInfo info;
		info.Configure(MakeFileId("{METADATA-SERIALIZATION-FAILURE}"), sourcePath, metadataPath);
		info.m_testValue = 7;
		const std::string previousContents = YAML::Dump(info.Serialize());
		WriteFile(metadataPath, previousContents);
		info.SetProcessingTimes(11, 13);
		const FileRevision previousRevision = info.GetMetadataRevision();
		info.m_testValue = 99;
		info.m_bThrowOnSerialize = true;

		Require(!info.AssetInfo::SaveMetaFile(), "serialization failure must be returned, not thrown");
		FileRevision preservedRevision;
		Require(ReadFile(metadataPath) == previousContents && info.GetMetadataRevision() == previousRevision &&
			Utils::TryGetFileRevision(metadataPath.string(), preservedRevision) && preservedRevision == previousRevision &&
			info.GetRuntimeMetadataLoadTime() == 13 && info.m_testValue == 99,
			"serialization failure must preserve the file revision and acknowledgement while retaining unsaved edits");
		info.m_bThrowOnSerialize = false;
		Require(info.AssetInfo::SaveMetaFile() && YAML::Load(ReadFile(metadataPath))["testValue"].as<int32_t>() == 99,
			"the same metadata object must be saveable after serialization recovers");
	}

	void TestBlockedMetadataSaveCanBeRetried()
	{
		TempDirectory directory("metadata-blocked-save");
		const auto sourcePath = directory.Path("Content/Ship.raw");
		const auto metadataPath = directory.Path("Content/Ship.raw.asset");
		const auto previousPath = directory.Path("Content/Previous.asset");
		const auto markerPath = metadataPath / "keep.txt";
		WriteFile(sourcePath, "source");
		TestAssetInfo info;
		info.Configure(MakeFileId("{METADATA-BLOCKED-SAVE}"), sourcePath, metadataPath);
		const std::string previousContents = YAML::Dump(info.Serialize());
		WriteFile(metadataPath, previousContents);
		info.SetProcessingTimes(11, 13);
		const FileRevision previousRevision = info.GetMetadataRevision();
		std::filesystem::rename(metadataPath, previousPath);
		WriteFile(markerPath, "keep");
		info.m_testValue = 99;

		Require(!info.AssetInfo::SaveMetaFile(), "a directory blocking the metadata destination must reject publication");
		Require(ReadFile(markerPath) == "keep" && ReadFile(previousPath) == previousContents &&
			info.GetMetadataRevision() == previousRevision && info.GetRuntimeMetadataLoadTime() == 13,
			"failed publication must preserve the blocker and previous acknowledgement");
		Require(std::filesystem::remove(markerPath) && std::filesystem::remove(metadataPath),
			"the fixture must remove only its own blocking directory");
		std::filesystem::rename(previousPath, metadataPath);
		Require(info.AssetInfo::SaveMetaFile(), "restoring the destination must allow the same save to succeed");
		FileRevision savedRevision;
		Require(YAML::Load(ReadFile(metadataPath))["testValue"].as<int32_t>() == 99 &&
			Utils::TryGetFileRevision(metadataPath.string(), savedRevision) && info.GetMetadataRevision() == savedRevision &&
			info.GetRuntimeMetadataLoadTime() == info.GetMetaLastModificationTime(),
			"retry must publish the retained edits and acknowledge the actual file");
	}

	void TestReadOnlyMetadataCannotBeSaved()
	{
		TempDirectory directory("metadata-read-only");
		const auto sourcePath = directory.Path("Content/Ship.raw");
		const auto metadataPath = directory.Path("Content/Ship.raw.asset");
		WriteFile(sourcePath, "source");
		WriteFile(metadataPath, "read-only metadata");
		TestAssetInfo info;
		info.Configure(MakeFileId("{METADATA-READ-ONLY}"), sourcePath, metadataPath);
		info.SetProcessingTimes(11, 13);
		const FileRevision previousRevision = info.GetMetadataRevision();
		info.SetWritable(false);
		Require(!info.AssetInfo::SaveMetaFile() && ReadFile(metadataPath) == "read-only metadata" &&
			info.GetMetadataRevision() == previousRevision && info.GetRuntimeMetadataLoadTime() == 13,
			"read-only metadata must report failure without changing bytes or acknowledgement");
	}

	Workspace::WorkspaceContext CreateWorkspaceContext(
		const TempDirectory& directory,
		const std::filesystem::path& folder = "Workspace")
	{
		const std::filesystem::path workspaceRoot =
			directory.Path(folder);
		std::filesystem::create_directories(
			directory.Path("Engine/Content"));
		std::filesystem::create_directories(
			workspaceRoot / "Content");
		WriteFile(
			workspaceRoot / "workspace.sailor",
			"manifestVersion: 1\n"
			"workspaceId: 00000000-0000-0000-0000-000000000131\n"
			"name: Asset Cache Contract\n"
			"enginePath: ../Engine\n"
			"engineReferenceKind: source\n"
			"contentPath: Content\n"
			"sourcePath: Source\n"
			"generatedProjectPath: Generated\n"
			"cachePath: Cache\n"
			"buildPath: Cache/Build\n"
			"logicOutputPath: Binaries\n"
			"logicModuleName: AssetCacheContract\n");
		const Workspace::WorkspaceContextResolveResult result =
			Workspace::ResolveWorkspaceContext(
				workspaceRoot,
				workspaceRoot / "workspace.sailor");
		Require(
			result.IsSuccess(),
			"asset cache contract workspace should resolve: " +
				result.m_message);
		return result.m_context;
	}

	void TestUtf8FileAccess()
	{
		using namespace Workspace;
		TempDirectory directory("utf8-file-access");
		const auto path = directory.Get() / PathFromUtf8("file \xD0\xAF \xC3\xA9 \xE8\x88\xB9 \xF0\x9F\x9A\xA2.bin");
		const std::string filename = PathToUtf8(path);
		const std::string boundedStorage = filename + ".not-the-file";
		const auto boundedPath = std::string_view(boundedStorage).substr(0, filename.size());
		const std::string payload("first\0second", 12);
		AssetRegistry::WriteTextFile(boundedPath, std::string_view(payload));
		Require(ReadFile(path) == payload && !std::filesystem::exists(PathFromUtf8(boundedStorage)),
			"UTF-8 path views must stop at their bound and preserve embedded zeros in file contents");
		std::string text;
		Require(AssetRegistry::ReadAllTextFile(filename, text) && text == payload &&
			AssetRegistry::ReadTextFile(boundedPath, text) && text == payload &&
			AssetRegistry::ReadTextFile(filename.c_str(), text) && text == payload &&
			AssetRegistry::ReadTextFile(path, text) && text == payload &&
			AssetRegistry::ReadTextFile(path.native(), text) && text == payload,
			"owned text, bounded views, C strings and native paths must address the same Unicode file");

		TVector<uint8_t> bytes, restored;
		bytes.Add(0); bytes.Add(0x7f); bytes.Add(0xff);
		AssetRegistry::WriteBinaryFile(filename, bytes);
		Require(AssetRegistry::ReadBinaryFile(boundedPath, restored) && restored == bytes &&
			AssetRegistry::ReadBinaryFile(path, restored) && restored == bytes,
			"binary helpers must use the same UTF-8 boundary as text helpers");
		AssetRegistry::WriteBinaryFile(path, bytes);
		Require(ReadFile(path) == std::string("\0\x7f\xff", 3), "native binary writes must preserve all bytes");
		std::string diagnostic;
		Require(!Platform::IsAtomicWriteComplete(Platform::AtomicWriteFile(path, "replacement", diagnostic,
			Platform::EAtomicWriteMode::FailIfExists)) && diagnostic.find(filename) != std::string::npos &&
			ReadFile(path) == std::string("\0\x7f\xff", 3),
			"failed atomic writes must report the Unicode path without replacing the file");

		FileRevision first, changed;
		Require(Utils::TryGetFileRevision(filename, first) && first.m_bIsValid,
			"a Unicode file must have an observable source revision");
		const auto timestamp = Utils::GetFileModificationTime(filename);
		Require(timestamp > 0, "the timestamp API must open the Unicode file");
		std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(2));
		Require(Utils::TryGetFileRevision(filename, changed) && changed != first &&
			Utils::GetFileModificationTime(filename) == timestamp + 2,
			"UTF-8 conversion must not change revision or time_t semantics");
		Require(!Utils::TryGetFileRevision(filename + ".missing", changed) && !changed.m_bIsValid &&
			Utils::GetFileModificationTime(filename + ".missing") == 0,
			"missing Unicode files must preserve the existing failure contract");
	}

	void TestUtf8RegistryPaths(bool bLazy)
	{
		using namespace Workspace;
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory("utf8-registry");
		const std::string unicode = "\xD0\xAF \xC3\xA9 \xE8\x88\xB9 \xF0\x9F\x9A\xA2";
		const auto context = CreateWorkspaceContext(directory, PathFromUtf8("workspace " + unicode));
		const std::string virtualPath = "ships " + unicode + "/sail " + unicode + ".raw";
		const auto sourcePath = context.GetContent() / PathFromUtf8(virtualPath);
		const auto metadataPath = PathFromUtf8(PathToUtf8(sourcePath) + ".asset");
		const FileId primaryId = MakeFileId("{UTF8-PRIMARY}");
		const FileId secondaryId = MakeFileId("{UTF8-SECONDARY}");
		WriteFile(sourcePath, "workspace source");
		WriteFile(metadataPath, YAML::Dump(CreateAssetInfoMetadata<AssetInfo>(primaryId, PathToUtf8(sourcePath.filename()))));
		const auto engineSource = context.GetEngineContent() / PathFromUtf8(virtualPath);
		WriteFile(engineSource, "engine source");
		WriteFile(PathFromUtf8(PathToUtf8(engineSource) + ".asset"),
			YAML::Dump(CreateAssetInfoMetadata<AssetInfo>(MakeFileId("{UTF8-ENGINE}"), PathToUtf8(engineSource.filename()))));

		FileId importedId;
		for (int cycle = 0; cycle < 2; ++cycle)
		{
			AssetRegistry registry(context);
			DefaultAssetInfoHandler handler(&registry);
			TVector<std::string> extensions;
			extensions.Add("raw"); extensions.Add("raw2");
			Require(registry.RegisterAssetInfoHandler(extensions, &handler), "register the actual default metadata handler");
			Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(),
				"both fresh and cached Unicode registries must scan successfully");
			const std::string storage = virtualPath + ":not-part-of-path";
			const auto view = std::string_view(storage).substr(0, virtualPath.size());
			Require(registry.GetOrLoadFile(view) == primaryId && registry.GetOrLoadFile(PathToUtf8(sourcePath)) == primaryId,
				"absolute and virtual Unicode paths must select the workspace override");
			auto* info = registry.GetAssetInfoPtr(primaryId);
			Require(info && std::filesystem::equivalent(PathFromUtf8(info->GetAssetFilepath()), sourcePath) &&
				info->GetAssetFilename() == PathToUtf8(sourcePath.filename()),
				"metadata must retain a UTF-8 source filename and resolve its native file");
			AssetRegistry::AssetReadLocation location;
			std::string contents;
			std::filesystem::path writable;
			Require(registry.ResolveContentFile(view, location) && location.m_virtualPath == virtualPath &&
				registry.ReadContentText(view, contents) && contents == "workspace source" &&
				registry.ResolveWorkspaceContentPathForWrite(view, writable) &&
				std::filesystem::equivalent(writable, sourcePath),
				"Unicode discovery, content reads and write resolution must agree");
			Require(info->SaveMetaFile() && YAML::Load(ReadFile(metadataPath))["filename"].as<std::string>() ==
				PathToUtf8(sourcePath.filename()), "metadata save must preserve the UTF-8 filename");
			const auto token = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(token), "processing must capture native source and metadata revisions");
			registry.CompleteAssetProcessing(token, true);
			Require(!registry.IsAssetExpired(info), "successful processing must acknowledge the same Unicode files");

			const auto directPath = sourcePath.parent_path() / PathFromUtf8("new " + unicode + ".raw");
			if (cycle == 0)
			{
				WriteFile(directPath, "new source");
				importedId = registry.GetOrLoadFile(PathToUtf8(directPath));
				Require(static_cast<bool>(importedId), "direct Unicode import must create its metadata");
				const auto secondaryPath = sourcePath.parent_path() / PathFromUtf8("detail " + unicode + ".raw2.asset");
				WriteFile(secondaryPath, YAML::Dump(CreateAssetInfoMetadata<AssetInfo>(secondaryId, PathToUtf8(sourcePath.filename()))));
				Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(),
					"a warm registry must discover new Unicode secondary metadata");
			}
			Require(registry.GetOrLoadFile(PathToUtf8(directPath)) == importedId,
				"direct import identity must survive cache reload");
			const auto* secondary = registry.GetAssetInfoPtr(secondaryId);
			Require(secondary && std::filesystem::equivalent(PathFromUtf8(secondary->GetAssetFilepath()), sourcePath),
				"secondary metadata must retain its Unicode source in eager and lazy loading");
		}
		Require(std::filesystem::is_regular_file(context.GetCache() / "AssetCache.yaml"),
			"the asset cache must remain in the Unicode workspace's own Cache folder");
	}

	void TestFileRevisionUsesOnlyTheFilesystemTimestamp()
	{
		TempDirectory directory("file-revision");
		const auto sourcePath = directory.Path("Source.raw");
		WriteFile(sourcePath, "first");
		const auto timestamp = std::filesystem::last_write_time(sourcePath);
		FileRevision first;
		Require(Utils::TryGetFileRevision(sourcePath.string(), first) && first.m_bIsValid,
			"an existing source should have a valid filesystem revision");

		WriteFile(sourcePath, "different contents and a different size");
		std::filesystem::last_write_time(sourcePath, timestamp);
		FileRevision next;
		Require(Utils::TryGetFileRevision(sourcePath.string(), next) && next == first,
			"content and size changes with the same timestamp must not change the revision");
		for (const auto delta : { std::chrono::seconds(2), std::chrono::seconds(-2) })
		{
			std::filesystem::last_write_time(sourcePath, timestamp + delta);
			Require(Utils::TryGetFileRevision(sourcePath.string(), next) && next != first,
				"both later and backdated writes must change the source revision");
		}

		FileRevision restored;
		restored.Deserialize(first.Serialize());
		Require(restored == first, "the timestamp and validity must round-trip through YAML");
		YAML::Node expanded = first.Serialize();
		expanded["fileSize"] = 0;
		expanded["contentHash"] = 0;
		restored.Deserialize(expanded);
		Require(!restored.m_bIsValid,
			"an expanded revision from an older cache layout must require regeneration");
		restored.Deserialize(YAML::Load("modificationTimeNanoseconds: invalid"));
		Require(!restored.m_bIsValid, "a revision must contain an integer timestamp");
		Require(!Utils::TryGetFileRevision(directory.Path("Missing.raw").string(), next) &&
			!next.m_bIsValid && next.m_modificationTimeNanoseconds == 0,
			"a missing source must clear a previously valid output revision");
		Require(!Utils::TryGetFileRevision(sourcePath.parent_path().string(), first) && !first.m_bIsValid,
			"directories must not have source-file revisions");
	}

	void TestExpandedRevisionCacheIsRegeneratedAtVersionOne()
	{
		TempDirectory directory("expanded-revision");
		const auto context = CreateWorkspaceContext(directory);
		const FileId fileId = MakeFileId("{ASSET-CACHE-EXPANDED-REVISION}");
		const auto sourcePath = context.GetContent() / "Model.glb";
		YAML::Node oldPayload = YAML::Load(TestAssetCache::SerializeAssetCachePayload(
			MakeCache(fileId.ToString(), sourcePath.string(), 10)));
		YAML::Node oldEntry = oldPayload["assetCache"]["assets"][fileId.ToString()];
		for (const char* field : { "sourceRevision", "metadataRevision" })
		{
			oldEntry[field]["fileSize"] = 0;
			oldEntry[field]["contentHash"] = 0;
		}
		const auto identity = Workspace::MakeWorkspaceCacheIdentity(
			"asset-cache", "asset-cache-v1", 1, context);
		std::string envelope;
		std::string diagnostic;
		Require(Workspace::SerializeWorkspaceCacheEnvelope(identity, YAML::Dump(oldPayload), envelope, diagnostic),
			"the stale revision fixture should have a valid version-one envelope");
		const auto cachePath = context.GetCache() / "AssetCache.yaml";
		WriteFile(cachePath, envelope);

		TestAssetCache cache;
		cache.Initialize(context);
		Require(cache.GetLastLoadResult().m_status == Workspace::EWorkspaceCacheLoadStatus::Corrupt &&
			!cache.Contains(fileId),
			"an old revision layout must not publish entries even in a matching v1 envelope");
		const auto reset = Workspace::LoadWorkspaceCacheEnvelope(cachePath, identity);
		Require(reset.IsLoaded() && YAML::Load(reset.m_payload)["assetCache"]["assets"].size() == 0,
			"the stale layout must be replaced by an empty current v1 cache");

		Require(cache.Update(fileId, 11, sourcePath.string(), MakeRevision()) && cache.SaveCache(),
			"normal import completion must repopulate the regenerated cache");
		TestAssetCache reloaded;
		reloaded.Initialize(context);
		Require(reloaded.GetLastLoadResult().IsLoaded() && reloaded.Contains(fileId),
			"a regenerated cache must load without another reset");
		const auto saved = Workspace::LoadWorkspaceCacheEnvelope(cachePath, identity);
		Require(saved.IsLoaded(), "the rewritten envelope must retain its version-one identity");
		const YAML::Node savedEntry = YAML::Load(saved.m_payload)["assetCache"]["assets"][fileId.ToString()];
		for (const char* field : { "sourceRevision", "metadataRevision" })
		{
			Require(savedEntry[field].IsMap() && savedEntry[field].size() == 1 &&
				savedEntry[field]["modificationTimeNanoseconds"].as<int64_t>() == MakeRevision().m_modificationTimeNanoseconds,
				"regenerated revision maps must contain only the timestamp");
		}
	}

	void WriteScanAssetFixture(
		const Workspace::WorkspaceContext& workspaceContext,
		std::string_view source = "source-v1")
	{
		WriteFile(
			workspaceContext.GetContent() / "Retry.raw",
			source);
		WriteFile(
			workspaceContext.GetContent() / "Retry.raw.asset",
			"fileId: '{ASSET-CACHE-IMPORT-CONTRACT}'\n"
			"filename: Retry.raw\n"
			"testValue: 7\n"
			"lateValue: 1\n");
	}

	void WriteTargetedUpdateFixture(
		const Workspace::WorkspaceContext& workspaceContext)
	{
		WriteFile(
			workspaceContext.GetContent() / "Shared.raw",
			"shared-source-v1");
		WriteFile(
			workspaceContext.GetContent() / "Shared.raw.asset",
			"fileId: '{TARGETED-UPDATE-PRIMARY}'\n"
			"filename: Shared.raw\n"
			"testValue: 1\n");
		WriteFile(
			workspaceContext.GetContent() / "Shared.raw2.asset",
			"fileId: '{TARGETED-UPDATE-SECONDARY}'\n"
			"filename: Shared.raw\n"
			"testValue: 2\n");
	}

	void RegisterRawHandler(
		AssetRegistry& registry,
		TestAssetInfoHandler& handler)
	{
		TVector<std::string> extensions;
		extensions.Add("raw");
		Require(
			registry.RegisterAssetInfoHandler(extensions, &handler),
			"the scan fixture handler should register for raw assets");
	}

	void RegisterTargetedUpdateHandler(
		AssetRegistry& registry,
		TargetedUpdateAssetInfoHandler& handler)
	{
		TVector<std::string> extensions;
		extensions.Add("raw");
		extensions.Add("raw2");
		Require(
			registry.RegisterAssetInfoHandler(extensions, &handler),
			"the targeted update handler should register for raw assets");
	}

	void TestBorrowedContentPaths(bool bLazy)
	{
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory("borrowed-content-paths");
		const auto context = CreateWorkspaceContext(directory);
		WriteScanAssetFixture(context);
		AssetRegistry registry(context);
		TestAssetInfoHandler handler;
		RegisterRawHandler(registry, handler);
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "scan the borrowed-path fixture");

		std::string source = "prefix:Retry.raw:not-part-of-the-path";
		const auto path = std::string_view(source).substr(7, 9);
		const FileId id = registry.GetOrLoadFile(path);
		Require(id && id == registry.GetOrLoadFile("Retry.raw"),
			"bounded and literal paths must resolve the same asset identity");
		Require(registry.GetAssetInfoPtr(path) == registry.GetAssetInfoPtr(id),
			"asset lookup must stop at the view boundary in eager and lazy registries");
		AssetRegistry::AssetReadLocation location;
		Require(registry.ResolveContentFile(path, location) && location.m_virtualPath == "Retry.raw",
			"content resolution must copy the bounded path into the result");
		std::string contents;
		Require(registry.ReadContentText(path, contents) && contents == "source-v1",
			"content text reads must accept paths without a trailing zero");
		TVector<char> bytes;
		Require(registry.ReadContentBinary(path, bytes) &&
			std::string_view(bytes.GetData(), bytes.Num()) == "source-v1",
			"binary content reads must use the same borrowed path contract");
		std::time_t timestamp = 0;
		Require(registry.GetContentFileModificationTime(path, timestamp) &&
			timestamp == Utils::GetFileModificationTime(location.m_physicalPath.string()),
			"content revision queries must resolve exactly the borrowed path");
		std::filesystem::path writable;
		Require(registry.ResolveWorkspaceContentPathForWrite(path, writable) &&
			writable == location.m_physicalPath,
			"write-path resolution must not include bytes following the view");
		Require(AssetRegistry::GetMetaFilePath(path) == "Retry.raw.asset",
			"metadata paths must append the suffix to the bounded input");
		source.assign(1024, 'x');
		Require(location.m_virtualPath == "Retry.raw" && registry.GetAssetInfoPtr(id),
			"resolved paths and registry records must own text after the input buffer changes");
		Require(!registry.ResolveContentFile({}, location) && !registry.GetAssetInfoPtr(std::string_view{}),
			"default-constructed empty views must not resolve an asset");
	}

	void TestScanListenerBatchBoundary(bool bLazy)
	{
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory("scan-listener-boundary");
		const auto context = CreateWorkspaceContext(directory);
		WriteScanAssetFixture(context);
		Tests::TaskTestApp app;
		auto& scheduler = app.GetScheduler();
		scheduler.AttachCurrentThreadAsMainThread();
		AssetRegistry registry(context, &scheduler);
		TargetedUpdateAssetInfoHandler handler;
		handler.m_registry = &registry;
		RegisterTargetedUpdateHandler(registry, handler);
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "seed listener batch fixture");
		RecordingAssetListener assets;
		ScanContentListener content;
		Sailor::TVector<std::string> events;
		AssetRegistry::AssetProcessingToken token;
		bool bSucceed = false;
		content.m_onStarted = [&]() { events.Emplace("begin"); };
		assets.m_onExpiredUpdate = [&](AssetInfoPtr info)
		{
			events.Emplace("update");
			token = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(token), "batch listener must capture the changed revision");
		};
		content.m_onFinished = [&]()
		{
			events.Emplace("end");
			auto task = Tasks::CreateTask<bool>("Finish scan listener batch"_h, [&, captured = token, bSucceed]()
			{
				registry.CompleteAssetProcessing(captured, bSucceed);
				return bSucceed;
			});
			task->Run();
			return task;
		};
		handler.Subscribe(&assets);
		registry.SubscribeContentChanges(&content);
		RewriteFileWithNewRevision(context.GetContent() / "Retry.raw", "changed source");
		for (bool succeed : { false, true })
		{
			bSucceed = succeed;
			events.Clear();
			Require(registry.ScanContentFolder(), "batch listeners must not block registry publication");
			Require(events == Sailor::TVector<std::string>{ "begin", "update", "end" },
				"scan notifications must be enclosed by exactly one begin/end pair");
			Require(!registry.CompleteScanProcessing(), "the scan must wait for the end-listener task");
			Tasks::ITaskPtr task;
			while (scheduler.TryFetchNextAvailiableTask(task, EThreadType::Worker))
			{
				task->Execute();
			}
			Require(registry.CompleteScanProcessing() == bSucceed, "end-listener failures must propagate and be retryable");
		}
		bool bCompletionQueued = false;
		bool bCompleted = false;
		bool bCompletedBeforeNextScan = false;
		content.m_onStarted = [&]()
		{
			if (bCompletionQueued) bCompletedBeforeNextScan = bCompleted;
		};
		content.m_onFinished = [&]()
		{
			if (bCompletionQueued) return Tasks::TaskPtr<bool>::Make(true);
			bCompletionQueued = true;
			auto task = Tasks::CreateTask<bool>("Acknowledge previous scan"_h, [&, captured = token]()
			{
				registry.CompleteAssetProcessing(captured, true);
				bCompleted = true;
				return true;
			}, EThreadType::Main);
			task->Run();
			return task;
		};
		RewriteFileWithNewRevision(context.GetContent() / "Retry.raw", "next source revision");
		Require(registry.ScanContentFolder() && !bCompleted, "leave a previous scan acknowledgement pending");
		std::jthread pump([&](std::stop_token stop)
		{
			while (!stop.stop_requested())
			{
				Tasks::ITaskPtr task;
				if (scheduler.TryFetchNextAvailiableTask(task, EThreadType::Worker)) task->Execute();
				else std::this_thread::yield();
			}
		});
		const bool bNextScan = registry.ScanContentFolder();
		scheduler.ProcessTasksOnMainThread();
		scheduler.WaitIdle(EThreadType::Worker);
		pump.request_stop();
		pump.join();
		Require(bNextScan && bCompletedBeforeNextScan && registry.CompleteScanProcessing(),
			"a new scan must finish the previous listener batch before resetting processing state");
		const size_t eventCount = events.Num();
		bool bWorkerScan = true;
		std::thread worker([&]() { bWorkerScan = registry.ScanContentFolder(); });
		worker.join();
		Require(!bWorkerScan && events.Num() == eventCount, "non-owner scans must not enter main-thread listener batches");
		registry.UnsubscribeContentChanges(&content);
		handler.Unsubscribe(&assets);
	}

	void TestScanBatchesProcessingCheckpoints(bool bLazy, bool bAsync)
	{
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory(bLazy ? "lazy-processing-batch" : "eager-processing-batch");
		const auto context = CreateWorkspaceContext(directory);
		Sailor::TVector<FileId> ids;
		Sailor::TVector<std::filesystem::path> paths;
		for (uint32_t i = 0; i < 8; ++i)
		{
			ids.Add(MakeFileId("{SCAN-BATCH-" + std::to_string(i) + "}"));
			paths.Add(context.GetContent() / ("Ship" + std::to_string(i) + ".raw"));
			WriteFile(*paths.Last(), "source-v1");
			WriteFile(paths.Last()->string() + ".asset",
				"fileId: '" + ids.Last()->ToString() + "'\nfilename: " +
				paths.Last()->filename().string() + "\ntestValue: 1\n");
		}
		TargetedUpdateAssetInfoHandler handler;
		{
			AssetRegistry seed(context);
			RegisterTargetedUpdateHandler(seed, handler);
			Require(seed.ScanContentFolder() && seed.CompleteScanProcessing(), "seed all scan watermarks");
		}
		for (uint32_t i = 0; i < 3; ++i)
		{
			RewriteFileWithNewRevision(paths[i], "source-v2");
		}
		Tests::TaskTestApp app;
		auto& scheduler = app.GetScheduler();
		scheduler.AttachCurrentThreadAsMainThread();
		AssetRegistry registry(context, bAsync ? &scheduler : nullptr);
		handler.m_registry = &registry;
		RegisterTargetedUpdateHandler(registry, handler);
		RecordingTargetedUpdateListener listener;
		uint32_t processed = 0;
		bool bRetryCheckpointVisible = true;
		listener.m_onUpdate = [&](AssetInfoPtr info, bool bExpired)
		{
			if (!bExpired)
			{
				return;
			}
			++processed;
			AssetCache restarted;
			restarted.Initialize(context);
			for (uint32_t i = 0; i < ids.Num(); ++i)
			{
				bRetryCheckpointVisible &= restarted.Contains(ids[i]) == (i >= 3);
			}
			auto token = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(token), "changed scan asset should start processing");
			if (processed == 1)
			{
				const auto obsolete = token;
				token = registry.BeginAssetProcessing(info);
				registry.CompleteAssetProcessing(obsolete, true);
			}
			if (bAsync)
			{
				auto acknowledge = Tasks::CreateTask<bool>("Acknowledge scan fixture"_h, [&, token]()
				{
					registry.CompleteAssetProcessing(token, true);
					return true;
				});
				registry.TrackScanProcessingTask(acknowledge);
				acknowledge->Run();
			}
			else
			{
				registry.CompleteAssetProcessing(token, true);
			}
		};
		handler.Subscribe(&listener);
		registry.TakeManifestWritesForTests();
		Require(registry.ScanContentFolder(), "scan batch should publish its registry generation");
		uint64_t writes = registry.TakeManifestWritesForTests();
		if (bAsync)
		{
			Require(writes == 1 && !registry.CompleteScanProcessing(), "unfinished scan must retain its retry checkpoint");
			Tasks::ITaskPtr task;
			while (scheduler.TryFetchNextAvailiableTask(task, EThreadType::Worker))
			{
				task->Execute();
			}
			Require(scheduler.GetNumTasks(EThreadType::Worker) == 0, "acknowledgements must release the scan commit task");
			writes += registry.TakeManifestWritesForTests();
		}
		Require(writes == 2, "three changed assets require two scan checkpoints, got " + std::to_string(writes));
		Require(processed == 3, "only the changed assets should need processing");
		Require(bRetryCheckpointVisible, "restart during any callback must retry every unfinished asset only");
		AssetCache restarted;
		restarted.Initialize(context);
		for (const FileId& id : ids)
		{
			Require(restarted.Contains(id), "completed scan results must survive restart");
		}
		Require(registry.CompleteScanProcessing(), "scan completion should observe the already committed result");
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "unchanged scan should succeed");
		Require(registry.TakeManifestWritesForTests() == 0 && processed == 3, "unchanged scan must not rewrite the manifest");
		for (uint32_t i = 0; i < 3; ++i)
		{
			RewriteFileWithNewRevision(paths[i], "source-v3");
		}
		Require(registry.ScanContentFolder(), "repeat the batch with already loaded metadata");
		if (bAsync)
		{
			Tasks::ITaskPtr task;
			while (scheduler.TryFetchNextAvailiableTask(task, EThreadType::Worker))
			{
				task->Execute();
			}
		}
		Require(registry.CompleteScanProcessing() && registry.TakeManifestWritesForTests() == 2 &&
			processed == 6 && bRetryCheckpointVisible, "loaded assets must use the same two scan checkpoints");
		handler.Unsubscribe(&listener);
	}

	void TestCompletedScanRevisionMustStillMatch(bool bLazy, bool bChangeMetadata)
	{
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory("completed-scan-revision");
		const auto context = CreateWorkspaceContext(directory);
		WriteScanAssetFixture(context);
		TargetedUpdateAssetInfoHandler handler;
		AssetRegistry registry(context);
		handler.m_registry = &registry;
		RegisterTargetedUpdateHandler(registry, handler);
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "seed the revision fixture");
		RewriteFileWithNewRevision(context.GetContent() / "Retry.raw", "changed-source");
		RecordingAssetListener listener;
		bool bChangeAfterCompletion = true;
		listener.m_onExpiredUpdate = [&](AssetInfoPtr info)
		{
			const auto token = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(token), "revision fixture should start processing");
			registry.CompleteAssetProcessing(token, true);
			if (bChangeAfterCompletion)
			{
				bChangeAfterCompletion = false;
				const auto path = bChangeMetadata ? info->GetMetaFilepath() : info->GetAssetFilepath();
				RewriteFileWithNewRevision(path, ReadFile(path) + "\n");
			}
		};
		handler.Subscribe(&listener);
		registry.ScanContentFolder();
		Require(!registry.CompleteScanProcessing(),
			"a revision changed after processing but before the checkpoint must fail completion");
		AssetCache restarted;
		restarted.Initialize(context);
		Require(!restarted.Contains(MakeFileId("{ASSET-CACHE-IMPORT-CONTRACT}")),
			"the changed result must remain unacknowledged after restart");
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "the newer revision must be retryable");
		handler.Unsubscribe(&listener);
	}

	void TestScanCheckpointFailureCanBeRetried(bool bLazy, bool bFailBeforeWork)
	{
		LazyAssetInfoLoadingScope lazyLoading(bLazy);
		TempDirectory directory("scan-checkpoint-failure");
		const auto context = CreateWorkspaceContext(directory);
		WriteTargetedUpdateFixture(context);
		WriteFile(context.GetContent() / "Healthy.raw", "unchanged source");
		WriteFile(context.GetContent() / "Healthy.raw.asset",
			"fileId: '{SCAN-RETRY-HEALTHY}'\nfilename: Healthy.raw\ntestValue: 1\n");
		TargetedUpdateAssetInfoHandler handler;
		{
			AssetRegistry seed(context);
			RegisterTargetedUpdateHandler(seed, handler);
			Require(seed.ScanContentFolder() && seed.CompleteScanProcessing(), "seed the failed scan fixture");
		}
		RewriteFileWithNewRevision(context.GetContent() / "Shared.raw", "changed source");
		const auto manifest = context.GetCache() / "AssetCache.yaml";
		const auto saved = directory.Path("saved-manifest.yaml");
		const auto marker = manifest / "keep";
		auto blockManifest = [&]()
		{
			std::filesystem::rename(manifest, saved);
			WriteFile(marker, "fixture-owned blocker");
		};
		AssetRegistry registry(context);
		handler.m_registry = &registry;
		RegisterTargetedUpdateHandler(registry, handler);
		RecordingTargetedUpdateListener listener;
		uint32_t processed = 0;
		bool bBlockCompletion = !bFailBeforeWork;
		listener.m_onUpdate = [&](AssetInfoPtr info, bool bExpired)
		{
			if (!bExpired)
			{
				return;
			}
			++processed;
			const auto token = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(token), "processing requires a persisted retry checkpoint");
			registry.CompleteAssetProcessing(token, true);
			if (bBlockCompletion)
			{
				bBlockCompletion = false;
				blockManifest();
			}
		};
		handler.Subscribe(&listener);
		if (bFailBeforeWork)
		{
			blockManifest();
		}
		Require(registry.ScanContentFolder() == !bFailBeforeWork, "only the pre-work failure should reject scan publication");
		Require(!registry.CompleteScanProcessing(), "either checkpoint failure must fail the scan result");
		Require(processed == (bFailBeforeWork ? 0u : 2u), "failed invalidation must not start any processing");
		Require(ReadFile(marker) == "fixture-owned blocker", "cache failure must preserve the blocking file");
		Require(std::filesystem::remove(marker) && std::filesystem::remove(manifest), "remove only fixture-owned blockers");
		std::filesystem::rename(saved, manifest);
		AssetCache restarted;
		restarted.Initialize(context);
		for (const char* id : { "{TARGETED-UPDATE-PRIMARY}", "{TARGETED-UPDATE-SECONDARY}" })
		{
			Require(restarted.Contains(MakeFileId(id)) == bFailBeforeWork,
				"failed completion must retain the pre-work retry checkpoint for both assets");
		}
		const uint32_t beforeRetry = processed;
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "checkpoint failure must be retryable");
		Require(processed == beforeRetry + 2, "retry must process both unacknowledged assets");
		Require(!registry.IsAssetExpired(registry.GetAssetInfoPtr(context.GetContent().string() + "/Healthy.raw")),
			"retry must preserve the healthy entry which keeps the lazy index active");
		handler.Unsubscribe(&listener);
	}

	void TestLazyScanDefersUnchangedMetadataMaterialization()
	{
		LazyAssetInfoLoadingScope lazyLoading(true);
		TempDirectory directory("lazy-materialization");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);
		{
			TestAssetInfoHandler handler;
			AssetRegistry registry(workspaceContext);
			RegisterRawHandler(registry, handler);
			Require(registry.ScanContentFolder() &&
				registry.CompleteScanProcessing(),
				"the empty v1 cache should be built by the existing eager scan");
		}

		const std::filesystem::path cachePath =
			workspaceContext.GetCache() / "AssetCache.yaml";
		std::ifstream cacheFile(cachePath, std::ios::binary);
		const std::string cacheContents{
			std::istreambuf_iterator<char>(cacheFile),
			std::istreambuf_iterator<char>()};
		Require(cacheContents.find("producerIdentity: asset-cache-v1") != std::string::npos &&
			cacheContents.find("payloadVersion: 1") != std::string::npos &&
			cacheContents.find("asset-cache-v2") == std::string::npos,
			"the rebuilt cache must use only the strict asset-cache-v1 identity");

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		AssetRegistry registry(workspaceContext);
		RegisterRawHandler(registry, handler);
		Require(registry.ScanContentFolder() &&
			registry.CompleteScanProcessing(),
			"the current v1 cache should initialize the lazy registry index");
		Require(handler.m_numLoads == 0,
			"an unchanged lazy scan must not read asset metadata");

		AssetInfoPtr materialized = registry.GetAssetInfoPtr(
			(workspaceContext.GetContent() / "Retry.raw").string());
		Require(materialized != nullptr && handler.m_numLoads == 1,
			"the first concrete lookup should materialize exactly one AssetInfo proxy");
		Require(registry.GetAssetInfoPtr(materialized->GetFileId()) == materialized &&
			handler.m_numLoads == 1,
			"subsequent lookups should reuse the materialized AssetInfo");

		AssetRegistry secondRegistry(workspaceContext);
		RegisterRawHandler(secondRegistry, handler);
		Require(secondRegistry.ScanContentFolder() &&
			secondRegistry.CompleteScanProcessing() && handler.m_numLoads == 1,
			"a second unchanged lazy registry must also defer metadata reads");
		const auto second = secondRegistry.GetAssetInfoPtr(materialized->GetFileId());
		Require(second && second != materialized && handler.m_numLoads == 2,
			"a fresh registry must materialize its own proxy and count the second read");
		Require(listener.m_events.IsEmpty(), "metadata lookups must not dispatch Content-writing import callbacks");
		Require(secondRegistry.GetOrLoadFile("Retry.raw") == second->GetFileId() &&
			listener.m_events == Sailor::TVector<std::string>{ "update:true" },
			"explicit import must dispatch the deferred notification exactly once");
	}

	void TestV2EnvelopeIsResetInsteadOfMigrated()
	{
		TempDirectory directory("reject-v2");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		const FileId oldFileId = MakeFileId("{ASSET-CACHE-OLD-V2}");
		const auto oldPayload = TestAssetCache::SerializeAssetCachePayload(
			MakeCache(
				oldFileId.ToString(),
				(workspaceContext.GetContent() / "Old.mat").string(),
				10));
		const Workspace::WorkspaceCacheIdentity oldIdentity =
			Workspace::MakeWorkspaceCacheIdentity(
				"asset-cache",
				"asset-cache-v2",
				2,
				workspaceContext);
		std::string oldEnvelope;
		std::string diagnostic;
		Require(Workspace::SerializeWorkspaceCacheEnvelope(
			oldIdentity,
			oldPayload,
			oldEnvelope,
			diagnostic),
			"the old-version rejection fixture should serialize: " + diagnostic);
		WriteFile(
			workspaceContext.GetCache() / "AssetCache.yaml",
			oldEnvelope);

		AssetCache cache;
		cache.Initialize(workspaceContext);
		Require(
			cache.GetLastLoadResult().m_status ==
				Workspace::EWorkspaceCacheLoadStatus::UnsupportedVersion,
			"an asset-cache-v2 envelope must be rejected instead of migrated");
		Require(!cache.Contains(oldFileId),
			"resetting the unsupported envelope must not publish old cache entries");

		std::ifstream cacheFile(
			workspaceContext.GetCache() / "AssetCache.yaml",
			std::ios::binary);
		const std::string rebuiltEnvelope{
			std::istreambuf_iterator<char>(cacheFile),
			std::istreambuf_iterator<char>()};
		Require(rebuiltEnvelope.find("producerIdentity: asset-cache-v1") != std::string::npos &&
			rebuiltEnvelope.find("payloadVersion: 1") != std::string::npos &&
			rebuiltEnvelope.find("asset-cache-v2") == std::string::npos,
			"the unsupported cache must be replaced directly with an empty strict v1 envelope");
	}

	void TestLazyScanLoadsOnlyNewSecondaryMetadata()
	{
		LazyAssetInfoLoadingScope lazyLoading(true);
		TempDirectory directory("lazy-new-secondary");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteFile(
			workspaceContext.GetContent() / "Shared.raw",
			"source");
		WriteFile(
			workspaceContext.GetContent() / "Shared.raw.asset",
			"fileId: '{LAZY-PRIMARY}'\n"
			"filename: Shared.raw\n"
			"testValue: 1\n");
		{
			TargetedUpdateAssetInfoHandler handler;
			AssetRegistry registry(workspaceContext);
			RegisterTargetedUpdateHandler(registry, handler);
			Require(registry.ScanContentFolder() &&
				registry.CompleteScanProcessing(),
				"the initial primary asset should build the strict v1 index");
		}

		WriteFile(
			workspaceContext.GetContent() / "Shared.raw2.asset",
			"fileId: '{LAZY-SECONDARY}'\n"
			"filename: Shared.raw\n"
			"testValue: 2\n");
		RecordingTargetedUpdateListener listener;
		TargetedUpdateAssetInfoHandler handler;
		handler.Subscribe(&listener);
		AssetRegistry registry(workspaceContext);
		RegisterTargetedUpdateHandler(registry, handler);
		Require(registry.ScanContentFolder() &&
			registry.CompleteScanProcessing(),
			"the lazy scan should register new secondary metadata");
		Require(listener.m_updatedFileIds.Num() == 1 &&
			listener.m_updatedFileIds[0] == MakeFileId("{LAZY-SECONDARY}"),
			"the lazy scan should read only the newly discovered secondary AssetInfo");
		Require(registry.GetAssetInfoPtr(
				MakeFileId("{LAZY-SECONDARY}")) != nullptr,
			"the new secondary AssetInfo should be immediately resolvable");
	}

	void TestScanCanonicalizesUuidMetadataIdentity()
	{
		TempDirectory directory("canonical-uuid-scan");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		const FileId portableId =
			MakeFileId("7810180E-F1BB-4C88-9C9B-28ED9B086974");
		WriteFile(
			workspaceContext.GetContent() / "Portable.raw",
			"portable-source");
		WriteFile(
			workspaceContext.GetContent() / "Portable.raw.asset",
			"fileId: '{7810180E-F1BB-4C88-9C9B-28ED9B086974}'\n"
			"filename: Portable.raw\n"
			"testValue: 9\n");

		{
			TargetedUpdateAssetInfoHandler handler;
			AssetRegistry registry(workspaceContext);
			RegisterTargetedUpdateHandler(registry, handler);
			Require(registry.ScanContentFolder() &&
				registry.CompleteScanProcessing(),
				"a Windows-style braced UUID must survive staged metadata loading");

			AssetInfoPtr assetInfo = registry.GetAssetInfoPtr(portableId);
			Require(assetInfo != nullptr &&
				assetInfo->GetFileId().ToString() == portableId.ToString(),
				"the staged registry must publish the canonical cross-platform UUID");
		}

		AssetCache reloadedCache;
		reloadedCache.Initialize(workspaceContext);
		Require(reloadedCache.Contains(portableId),
			"the canonical UUID must remain resolvable after reloading the asset cache");
	}

	void TestPayloadRoundTrip()
	{
		const FileId fileId = MakeFileId("{ASSET-CACHE-ROUNDTRIP}");
		const auto source = MakeCache(
			fileId.ToString(),
			"/workspace/Content/Test.mat",
			40);
		const std::string payload = TestAssetCache::SerializeAssetCachePayload(source);
		const YAML::Node serializedEntry = YAML::Load(payload)["assetCache"]["assets"][fileId.ToString()];
		Require(serializedEntry.IsMap() && serializedEntry.size() == 7,
			"persisted asset cache v1 entries must contain the watermark and lazy index fields");
		const YAML::Node serializedRevision = serializedEntry["sourceRevision"];
		Require(serializedRevision.IsMap() && serializedRevision.size() == 1 &&
			serializedRevision["modificationTimeNanoseconds"].as<int64_t>() == MakeRevision().m_modificationTimeNanoseconds,
			"persisted source revisions must contain only the filesystem timestamp");
		Require(payload.find("metadataLoadTime") == std::string::npos &&
			payload.find("metadataPath") == std::string::npos &&
			serializedEntry["metadataFilename"].as<std::string>() == "Test.mat.asset",
			"the cache must persist only the colocated metadata filename, never runtime metadata state or a metadata path");

		TestAssetCache::CacheData loaded;
		std::string diagnostic;
		Require(
			TestAssetCache::TryDeserializeAssetCachePayload(payload, loaded, diagnostic),
			"current asset payload should load: " + diagnostic);
		Require(loaded.m_assets.ContainsKey(fileId), "round-tripped payload should retain its file id");
		const auto entry = loaded.m_assets[fileId];
		Require(entry.m_fileId == fileId, "round-tripped entry identity should match its map key");
		Require(entry.m_assetImportTime == 40, "round-tripped asset import time should be preserved");
		Require(!entry.m_sourcePath.empty(), "round-tripped source path should be normalized");
		const FileRevision expectedRevision = MakeRevision();
		Require(
			entry.m_sourceRevision.m_modificationTimeNanoseconds ==
				expectedRevision.m_modificationTimeNanoseconds &&
			entry.m_sourceRevision.m_bIsValid == expectedRevision.m_bIsValid,
			"round-tripped serialized source revision fields should be preserved");
	}

	void TestEmptyPayloadRoundTrip()
	{
		const TestAssetCache::CacheData source;
		const std::string payload = TestAssetCache::SerializeAssetCachePayload(source);

		TestAssetCache::CacheData loaded;
		std::string diagnostic;
		Require(
			TestAssetCache::TryDeserializeAssetCachePayload(payload, loaded, diagnostic),
			"deterministic empty asset payload should load: " + diagnostic);
		Require(loaded.m_assets.Num() == 0, "empty asset payload should remain empty");
	}

	void TestPreV1PayloadIsRejected()
	{
		const std::string preV1Payload =
			"assetCache:\n"
			"  assets:\n"
			"    '{ASSET-CACHE-PRE-V1}':\n"
			"      fileId: '{ASSET-CACHE-PRE-V1}'\n"
			"      assetImportTime: 7\n"
			"      sourcePath: '/workspace/Content/Test.mat'\n";
		TestAssetCache::CacheData destination;
		std::string diagnostic;
		Require(!TestAssetCache::TryDeserializeAssetCachePayload(
			preV1Payload,
			destination,
			diagnostic),
			"a pre-v1 entry must not be accepted by the strict v1 cache schema");
		Require(!diagnostic.empty(),
			"the rejected pre-v1 payload should return an actionable diagnostic");
	}

	void TestCorruptPayloadDoesNotPartiallyPublish()
	{
		const FileId retainedId = MakeFileId("{ASSET-CACHE-RETAINED}");
		auto destination = MakeCache(
			retainedId.ToString(),
			"/workspace/Content/Retained.mat",
			6);

		const std::string corruptPayload =
			"assetCache:\n"
			"  assets:\n"
			"    '{ASSET-CACHE-CORRUPT}':\n"
			"      fileId: '{ASSET-CACHE-CORRUPT}'\n"
			"      assetImportTime: 7\n"
			"      sourcePath: ''\n"
			"      sourceRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      metadataFilename: Test.mat.asset\n"
			"      metadataRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      assetInfoType: Sailor::MaterialAssetInfo\n";
		std::string diagnostic;
		Require(
			!TestAssetCache::TryDeserializeAssetCachePayload(corruptPayload, destination, diagnostic),
			"empty sourcePath should reject the complete payload");
		Require(!diagnostic.empty(), "corrupt asset payload should return an actionable diagnostic");
		Require(destination.m_assets.Num() == 1 && destination.m_assets.ContainsKey(retainedId),
			"failed payload validation must not partially replace existing state");
	}

	void TestMismatchedEntryIdentityIsCorrupt()
	{
		const std::string payload =
			"assetCache:\n"
			"  assets:\n"
			"    '{ASSET-CACHE-KEY}':\n"
			"      fileId: '{ASSET-CACHE-OTHER}'\n"
			"      assetImportTime: 8\n"
			"      sourcePath: '/workspace/Content/Test.mat'\n"
			"      sourceRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      metadataFilename: Test.mat.asset\n"
			"      metadataRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      assetInfoType: Sailor::MaterialAssetInfo\n";

		TestAssetCache::CacheData destination;
		std::string diagnostic;
		Require(
			!TestAssetCache::TryDeserializeAssetCachePayload(payload, destination, diagnostic),
			"an entry whose fileId disagrees with its map key should be rejected");
		Require(diagnostic.find("mismatched") != std::string::npos,
			"identity mismatch diagnostic should explain the corruption");
	}

	void TestDirectDeserializeDoesNotThrowOnCorruptData()
	{
		TestAssetCache::CacheData destination = MakeCache(
			"{ASSET-CACHE-PRESERVE-ON-THROW}",
			"/workspace/Content/Preserved.mat",
			98);

		const std::string corruptPayload =
			"assetCache:\n"
			"  assets:\n"
			"    '{ASSET-CACHE-THROW}':\n"
			"      fileId: '{ASSET-CACHE-THROW}'\n"
			"      assetImportTime: abc\n"
			"      sourcePath: '/workspace/Content/Test.mat'\n"
			"      sourceRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      metadataFilename: Test.mat.asset\n"
			"      metadataRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      assetInfoType: Sailor::MaterialAssetInfo\n";
		const YAML::Node node = YAML::Load(corruptPayload)["assetCache"];

		try
		{
			destination.Deserialize(node);
		}
		catch (const std::exception& exception)
		{
			throw std::runtime_error("Asset cache direct Deserialize should never throw: " + std::string(exception.what()));
		}
		catch (...)
		{
			throw std::runtime_error("Asset cache direct Deserialize should never throw.");
		}

		Require(destination.m_assets.Num() == 0, "corrupt direct deserialize payload should not leave stale data");
	}

	void TestEntryDeserializeDoesNotThrow()
	{
		TestAssetCache::CacheEntry entry{};
		const YAML::Node invalidEntry = YAML::Load(
			"fileId:\n"
			"  list: value\n"
			"assetImportTime: invalid\n"
			"sourcePath: ''");

		try
		{
			entry.Deserialize(invalidEntry);
		}
		catch (const std::exception& exception)
		{
			throw std::runtime_error("Asset cache entry Deserialize should never throw: " + std::string(exception.what()));
		}
		catch (...)
		{
			throw std::runtime_error("Asset cache entry Deserialize should never throw.");
		}
	}

	void TestImportAndUpdateCallbackContract()
	{
		TempDirectory directory("callback-contract");
		const std::filesystem::path sourcePath = directory.Path("Content/New.shader");
		WriteFile(sourcePath, "stages: []");

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		AssetInfoPtr imported = handler.ImportAsset(sourcePath.string(), {}, true, false);
		Require(imported != nullptr, "a new raw asset should be imported");
		Require(listener.m_events == Sailor::TVector<std::string>({ "update:false", "import" }),
			"a new raw asset must dispatch Update(false) followed by exactly one Import callback");
		Require(static_cast<TestAssetInfo*>(imported)->m_numMetaSaves == 0,
			"notification must not rewrite the default metadata already saved by import");
		const YAML::Node importedMetadata = YAML::LoadFile(
			AssetRegistry::GetMetaFilePath(sourcePath.string()));
		Require(importedMetadata["assetInfoType"].as<std::string>() == "Sailor::AssetInfo",
			"the shared import path must add its handler's canonical AssetInfo type");
		listener.m_onImport = [](AssetInfoPtr info)
		{
			Require(info->SaveMetaFile(), "a listener may persist its intentional metadata changes");
		};
		handler.NotifyImportAsset(imported);
		Require(static_cast<TestAssetInfo*>(imported)->m_numMetaSaves == 1,
			"notification must not repeat a metadata save performed by its listener");
		delete imported;

		listener.m_events.Clear();
		TestAssetInfo changed;
		changed.SetPendingUpdate(true);
		handler.NotifyUpdateAssetInfo(&changed);
		Require(listener.m_events == Sailor::TVector<std::string>({ "update:true" }),
			"an existing raw or metadata change must dispatch Update(true) without Import");
	}

	void TestImportNeverOverwritesExistingMetadata()
	{
		TempDirectory directory("import-preserves-metadata");
		const std::filesystem::path sourcePath = directory.Path("Content/New.shader");
		const std::filesystem::path metadataPath = directory.Path("Content/New.shader.asset");
		WriteFile(sourcePath, "stages: []");
		const std::string userMetadata =
			"fileId: '{USER-CREATED-METADATA}'\n"
			"filename: New.shader\n";
		WriteFile(metadataPath, userMetadata);

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		AssetInfoPtr imported = handler.ImportAsset(sourcePath.string(), {}, true, false);
		Require(imported == nullptr,
			"import must fail when a metadata sidecar already exists");
		std::ifstream metadataFile(metadataPath);
		const std::string preserved(
			(std::istreambuf_iterator<char>(metadataFile)),
			std::istreambuf_iterator<char>());
		metadataFile.close();
		Require(preserved == userMetadata,
			"import must never truncate or replace a user-created metadata sidecar");
		Require(listener.m_events.IsEmpty(),
			"a rejected import must not notify asset listeners");

		std::filesystem::remove(metadataPath);
		imported = handler.ImportAsset(sourcePath.string(), {}, false, false);
		Require(imported != nullptr,
			"a missing metadata sidecar should still be created exclusively");
		WriteFile(metadataPath, userMetadata);
		Require(!handler.DiscardImportedMetadataIfUnchanged(imported),
			"rollback must not delete metadata edited after exclusive creation");
		Require(std::filesystem::is_regular_file(metadataPath),
			"concurrently edited metadata must remain on disk");
		delete imported;

		std::filesystem::remove(metadataPath);
		imported = handler.ImportAsset(sourcePath.string(), {}, false, false);
		Require(imported != nullptr && handler.DiscardImportedMetadataIfUnchanged(imported),
			"rollback should remove an unchanged sidecar created by this import");
		Require(!std::filesystem::exists(metadataPath),
			"discarded generated metadata should be absent for the next import attempt");
		delete imported;
	}

	void TestRejectedReloadRestoresTheLiveAsset()
	{
		TempDirectory directory("reload-rollback");
		const std::filesystem::path sourcePath = directory.Path("Content/Existing.raw");
		const std::filesystem::path metadataPath = directory.Path("Content/Existing.raw.asset");
		WriteFile(sourcePath, "source");
		WriteFile(
			metadataPath,
			"fileId: '{ASSET-CACHE-RELOAD-ROLLBACK}'\n"
			"testValue: 99\n"
			"lateValue: invalid\n");

		TestAssetInfo info;
		const FileId fileId = MakeFileId("{ASSET-CACHE-RELOAD-ROLLBACK}");
		info.Configure(fileId, sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		info.m_testValue = 7;

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		Require(!handler.ReloadAssetInfo(&info, true, false),
			"a partially invalid metadata reload should be rejected");
		Require(info.GetFileId() == fileId && info.m_testValue == 7,
			"a rejected metadata reload must restore the previous live object state");
		Require(listener.m_events.IsEmpty(),
			"a rejected metadata reload must not notify importers");
		bool bLiveDeserializeCalled = false;
		info.m_onDeserialize = [&]() { bLiveDeserializeCalled = true; };
		info.m_bThrowOnSerialize = true;
		RewriteFileWithNewRevision(metadataPath,
			"fileId: '{ASSET-CACHE-RELOAD-ROLLBACK}'\ntestValue: 99\nlateValue: 1\n");
		Require(handler.ReloadAssetInfo(&info, true, false) && info.m_testValue == 99 &&
			!bLiveDeserializeCalled && info.m_bThrowOnSerialize && info.m_onDeserialize && info.m_numMetaSaves == 0,
			"reload must not serialize/decode the live object or replace its runtime-only state");
		Require(listener.m_events == Sailor::TVector<std::string>{ "update:true" },
			"the repaired metadata must publish once without a YAML snapshot of the live object");
	}

	void TestModelMetadataReloadMatchesFreshLoad()
	{
		TempDirectory directory("model-metadata-reload");
		const auto context = CreateWorkspaceContext(directory);
		AssetRegistry registry(context);
		ModelAssetInfoHandler handler(&registry);
		const auto source = context.GetContent() / "Ship.glb";
		const auto metadataPath = std::filesystem::path(source.string() + ".asset");
		WriteFile(source, "model source");
		const FileId id = MakeFileId("{MODEL-METADATA-RELOAD}");
		auto metadata = CreateAssetInfoMetadata<ModelAssetInfo>(id, "Ship.glb");
		metadata["unitScale"] = 2.0f;
		metadata["numGeneratedLods"] = 5u;
		metadata["bGenerateLods"] = false;
		metadata["materials"] = TVector<FileId>{ MakeFileId("{MODEL-MATERIAL}") };
		WriteFile(metadataPath, YAML::Dump(metadata));
		TUniquePtr<AssetInfo> owned(handler.LoadAssetInfo(metadataPath.string(), "Ships/Ship.glb.asset",
			EAssetMountKind::Engine, false, false, false));
		auto* live = owned.DynamicCast<ModelAssetInfo>();
		Require(live && live->GetUnitScale() == 2.0f && !live->ShouldGenerateLods(), "load authored model metadata");
		metadata.remove("unitScale");
		metadata.remove("numGeneratedLods");
		metadata.remove("bGenerateLods");
		metadata.remove("materials");
		metadata["folder"] = "/must-not-be-used/";
		metadata["assetImportTime"] = -100;
		metadata["bWritable"] = true;
		RewriteFileWithNewRevision(metadataPath, YAML::Dump(metadata));
		RecordingAssetListener listener;
		listener.m_onExpiredUpdate = [&](AssetInfoPtr updated)
		{
			Require(updated == live && live->GetUnitScale() == 1.0f && live->ShouldGenerateLods() &&
				live->GetDefaultMaterials().IsEmpty(), "listeners must observe complete typed defaults at the original address");
		};
		handler.Subscribe(&listener);
		Require(handler.ReloadAssetInfo(live, true, false), "full metadata reload must succeed");
		TUniquePtr<AssetInfo> cold(handler.LoadAssetInfo(metadataPath.string(), "Ships/Ship.glb.asset",
			EAssetMountKind::Engine, false, false, false));
		Require(cold && YAML::Dump(live->Serialize()) == YAML::Dump(cold->Serialize()),
			"removed model properties must reset to the same defaults as a fresh load");
		Require(live == owned.GetRawPtr() && live->GetFileId() == id &&
			live->GetAssetFilepath() == Workspace::PathToUtf8(source) && live->GetMetaFilepath() == metadataPath.string() &&
			live->GetVirtualAssetFilepath() == "Ships/Ship.glb" &&
			live->GetMountKind() == EAssetMountKind::Engine && !live->IsWritable() &&
			!live->IsMetaExpired() && !live->IsAssetExpired(),
			"reload must preserve identity and runtime path/mount state instead of accepting runtime YAML keys");
		Require(listener.m_events == Sailor::TVector<std::string>{ "update:true" },
			"a successful full reload must notify existing listeners exactly once");
		const auto retained = YAML::Dump(live->Serialize());
		metadata["numGeneratedLods"] = 7u;
		metadata["unitScale"] = "invalid";
		RewriteFileWithNewRevision(metadataPath, YAML::Dump(metadata));
		Require(!handler.ReloadAssetInfo(live, true, false) && YAML::Dump(live->Serialize()) == retained &&
			listener.m_events.Num() == 1 && live->IsMetaExpired(),
			"a late invalid property must leave every live metadata field and notification unchanged");
		metadata.remove("unitScale");
		metadata["fileId"] = MakeFileId("{OTHER-MODEL}");
		RewriteFileWithNewRevision(metadataPath, YAML::Dump(metadata));
		Require(!handler.ReloadAssetInfo(live, true, false) && YAML::Dump(live->Serialize()) == retained,
			"in-place metadata reload must reject a different FileId");
		metadata["fileId"] = id;
		WriteFile(context.GetContent() / "Other.glb", "different source");
		metadata["filename"] = "Other.glb";
		RewriteFileWithNewRevision(metadataPath, YAML::Dump(metadata));
		Require(!handler.ReloadAssetInfo(live, true, false) && YAML::Dump(live->Serialize()) == retained &&
			live->GetAssetFilepath() == Workspace::PathToUtf8(source) && listener.m_events.Num() == 1,
			"in-place metadata reload must not silently retarget the registered source path");
		metadata["filename"] = "Ship.glb";
		RewriteFileWithNewRevision(metadataPath, YAML::Dump(metadata));
		const auto missingSource = context.GetContent() / "Ship.hidden";
		std::filesystem::rename(source, missingSource);
		Require(!handler.ReloadAssetInfo(live, true, false) && YAML::Dump(live->Serialize()) == retained &&
			live->GetVirtualAssetFilepath() == "Ships/Ship.glb" && listener.m_events.Num() == 1,
			"a missing source must reject complete parsed metadata without changing the live object");
		std::filesystem::rename(missingSource, source);
		Require(handler.ReloadAssetInfo(live, true, false) && live->GetNumGeneratedLods() == 7u &&
			listener.m_events.Num() == 2, "restoring the source must allow the rejected revision to retry");
		handler.Unsubscribe(&listener);
	}

	template<typename TAssetInfo, typename THandler>
	void TestTypedMetadataReloadDefaults(const std::string& filename, const std::string& metadataFilename,
		const YAML::Node& authoredFields)
	{
		TempDirectory directory("typed-metadata-reload");
		const auto context = CreateWorkspaceContext(directory);
		AssetRegistry registry(context);
		THandler handler(&registry);
		WriteFile(context.GetContent() / filename, "source");
		const auto path = context.GetContent() / metadataFilename;
		const FileId id = FileId::CreateNewFileId();
		auto metadata = CreateAssetInfoMetadata<TAssetInfo>(id, filename);
		for (const auto& field : authoredFields) metadata[field.first.as<std::string>()] = field.second;
		WriteFile(path, YAML::Dump(metadata));
		TUniquePtr<AssetInfo> live(handler.LoadAssetInfo(path.string(), metadataFilename,
			EAssetMountKind::Workspace, true, false, false));
		Require(live && dynamic_cast<TAssetInfo*>(live.GetRawPtr()), "cold load must retain the concrete metadata type");
		for (const auto& field : authoredFields)
		{
			const auto key = field.first.as<std::string>();
			Require(YAML::Dump(live->Serialize()[key]) == YAML::Dump(field.second), "authored typed field must load: " + key);
			metadata.remove(key);
		}
		RewriteFileWithNewRevision(path, YAML::Dump(metadata));
		Require(handler.ReloadAssetInfo(live.GetRawPtr(), false, false), "typed metadata reload must succeed");
		TUniquePtr<AssetInfo> cold(handler.LoadAssetInfo(path.string(), metadataFilename,
			EAssetMountKind::Workspace, true, false, false));
		Require(cold && YAML::Dump(live->Serialize()) == YAML::Dump(cold->Serialize()),
			"all removed typed metadata properties must match a fresh load");
		Require(live->GetFileId() == id && live->GetAssetFilename() == filename &&
			live->GetMetaFilepath() == path.string() && live->GetVirtualAssetFilepath() == filename,
			"secondary metadata must retain the shared source filename independently of its sidecar name");
		if (metadataFilename != filename + ".asset")
		{
			metadata.remove("filename");
			RewriteFileWithNewRevision(path, YAML::Dump(metadata));
			Require(!handler.ReloadAssetInfo(live.GetRawPtr(), false, false) && live->GetAssetFilename() == filename,
				"removing a secondary source binding must not silently reuse the previous filename");
			TUniquePtr<AssetInfo> missing(handler.LoadAssetInfo(path.string(), metadataFilename,
				EAssetMountKind::Workspace, true, false, false));
			Require(!missing, "cold loading the same unbound secondary metadata must also fail");
		}
		else
		{
			metadata.remove("filename");
			RewriteFileWithNewRevision(path, YAML::Dump(metadata));
			Require(handler.ReloadAssetInfo(live.GetRawPtr(), false, false),
				"primary metadata may still derive its source filename from the sidecar");
			TUniquePtr<AssetInfo> implicit(handler.LoadAssetInfo(path.string(), metadataFilename,
				EAssetMountKind::Workspace, true, false, false));
			Require(implicit && YAML::Dump(implicit->Serialize()) == YAML::Dump(live->Serialize()),
				"implicit primary filenames must match in cold load and reload");
		}
	}

	void TestRawEditDispatchesExpiredUpdateWithoutImport()
	{
		TempDirectory directory("raw-expired-callback");
		const std::filesystem::path sourcePath = directory.Path("Content/Existing.raw");
		const std::filesystem::path metadataPath = directory.Path("Content/Existing.raw.asset");
		WriteFile(sourcePath, "source-v1");
		WriteFile(
			metadataPath,
			"fileId: '{ASSET-CACHE-RAW-EXPIRED}'\n"
			"testValue: 7\n"
			"lateValue: 1\n");

		const std::filesystem::file_time_type initialSourceTime =
			std::filesystem::file_time_type::clock::now() - std::chrono::seconds(20);
		std::filesystem::last_write_time(sourcePath, initialSourceTime);
		TestAssetInfo info;
		info.Configure(MakeFileId("{ASSET-CACHE-RAW-EXPIRED}"), sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		WriteFile(sourcePath, "source-v2");
		std::filesystem::last_write_time(
			sourcePath,
			initialSourceTime + std::chrono::seconds(2));
		Require(info.IsAssetExpired(),
			"a newer raw source timestamp should expire the runtime revision");

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		std::string reprocessedSource;
		listener.m_onExpiredUpdate = [&reprocessedSource](AssetInfoPtr updatedInfo)
		{
			std::ifstream source(updatedInfo->GetAssetFilepath(), std::ios::binary);
			reprocessedSource.assign(
				std::istreambuf_iterator<char>(source),
				std::istreambuf_iterator<char>());
		};
		handler.Subscribe(&listener);
		Require(handler.ReloadAssetInfo(&info, true, false),
			"an existing asset with a changed raw file should reload its metadata");
		Require(listener.m_events == Sailor::TVector<std::string>({ "update:true" }),
			"a raw edit must dispatch exactly Update(true) and never Import");
		Require(reprocessedSource == "source-v2",
			"Update(true) must let an importer reprocess the changed raw source");
		Require(!info.IsAssetExpired(),
			"a successfully dispatched raw edit should advance the in-memory processing watermark");
	}

	void TestMetadataEditDispatchesExpiredUpdateWithoutImport()
	{
		TempDirectory directory("meta-expired-callback");
		const std::filesystem::path sourcePath = directory.Path("Content/Existing.raw");
		const std::filesystem::path metadataPath = directory.Path("Content/Existing.raw.asset");
		WriteFile(sourcePath, "source");
		WriteFile(
			metadataPath,
			"fileId: '{ASSET-CACHE-META-EXPIRED}'\n"
			"testValue: 7\n"
			"lateValue: 1\n");

		const std::filesystem::file_time_type initialMetadataTime =
			std::filesystem::file_time_type::clock::now() - std::chrono::seconds(20);
		std::filesystem::last_write_time(metadataPath, initialMetadataTime);
		TestAssetInfo info;
		info.Configure(MakeFileId("{ASSET-CACHE-META-EXPIRED}"), sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());

		WriteFile(
			metadataPath,
			"fileId: '{ASSET-CACHE-META-EXPIRED}'\n"
			"testValue: 9\n"
			"lateValue: 1\n");
		std::filesystem::last_write_time(
			metadataPath,
			initialMetadataTime + std::chrono::seconds(2));
		Require(info.IsMetaExpired(),
			"a newer metadata timestamp should expire the runtime revision");

		TestAssetInfoHandler handler;
		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		Require(handler.ReloadAssetInfo(&info, true, false),
			"an existing asset with changed metadata should reload");
		Require(listener.m_events == Sailor::TVector<std::string>({ "update:true" }),
			"a metadata edit must dispatch exactly Update(true) and never Import");
		Require(info.m_testValue == 9,
			"Update(true) should observe the newly loaded metadata values");
		Require(!info.IsMetaExpired(),
			"a successfully dispatched metadata edit should advance its processing watermark");
	}

	void TestConcurrentMetadataEditDoesNotAdvanceTheWatermark()
	{
		TempDirectory directory("reload-concurrent-edit");
		const std::filesystem::path sourcePath = directory.Path("Content/Existing.raw");
		const std::filesystem::path metadataPath = directory.Path("Content/Existing.raw.asset");
		WriteFile(sourcePath, "source");
		WriteFile(
			metadataPath,
			"fileId: '{ASSET-CACHE-RELOAD-CONCURRENT}'\n"
			"testValue: 99\n"
			"lateValue: 1\n");

		TestAssetInfo info;
		const FileId fileId = MakeFileId("{ASSET-CACHE-RELOAD-CONCURRENT}");
		info.Configure(fileId, sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		info.m_testValue = 7;
		const std::filesystem::file_time_type initialMetaTime =
			std::filesystem::last_write_time(metadataPath);
		TestAssetInfoHandler handler;
		handler.m_onDeserialize = [&]()
		{
			std::filesystem::last_write_time(
				metadataPath,
				initialMetaTime + std::chrono::seconds(2));
		};

		RecordingAssetListener listener;
		handler.Subscribe(&listener);
		Require(!handler.ReloadAssetInfo(&info, true, false),
			"metadata modified during deserialization should reject the reload");
		Require(info.GetFileId() == fileId && info.m_testValue == 7,
			"a concurrent metadata edit must restore the previous live state");
		Require(info.IsMetaExpired(),
			"the concurrently edited metadata must remain expired for the next reload");
		Require(listener.m_events.IsEmpty(),
			"a concurrent metadata edit must not notify importers or advance processing watermarks");
	}

	void TestUpdateTracksAssetImportStateAndPreservesDirtyState()
	{
		TestAssetCache cache;
		const FileId fileId = MakeFileId("{ASSET-CACHE-UPDATE}");
		const std::string sourcePath = "/workspace/Content/Test.mat";
		const FileRevision sourceRevision = MakeRevision();

		Require(cache.Update(fileId, 90, sourcePath, sourceRevision),
			"new asset import state should change the cache");
		Require(cache.IsDirty(), "new asset import state should mark the cache dirty");
		Require(!cache.Update(fileId, 90, sourcePath, sourceRevision),
			"unchanged asset import state should be a no-op");
		Require(cache.IsDirty(), "a no-op update must not clear an already dirty cache");
		Require(cache.Update(fileId, 91, sourcePath, sourceRevision),
			"a later successful asset import should change the source watermark");
		Require(cache.Update(fileId, 91, sourcePath, MakeRevision(123456790)),
			"a changed source timestamp should change the source watermark");
		Require(!cache.Update(fileId, 91, sourcePath, MakeRevision(123456790)),
			"the acknowledged source timestamp should not change the cache again");
		Require(cache.Update(fileId, 91, sourcePath + ".moved", MakeRevision(123456790)),
			"a source path change should change the cache");
	}

	void TestUpdateCopiesBorrowedText()
	{
		TestAssetCache cache;
		const FileId fileId = MakeFileId("{ASSET-CACHE-BORROWED-TEXT}");
		const FileRevision revision = MakeRevision();
		constexpr std::string_view sourcePath = "/workspace/Content/Borrowed.mat";
		constexpr std::string_view metadataFilename = "Borrowed.mat.asset";
		constexpr std::string_view assetInfoType = "Sailor::MaterialAssetInfo";
		{
			std::string source = "prefix:" + std::string(sourcePath) + ":suffix";
			std::string metadata = "prefix:" + std::string(metadataFilename) + ":suffix";
			std::string type = "prefix:" + std::string(assetInfoType) + ":suffix";
			Require(cache.Update(fileId, 90,
				std::string_view(source).substr(7, sourcePath.size()), revision,
				std::string_view(metadata).substr(7, metadataFilename.size()), revision,
				std::string_view(type).substr(7, assetInfoType.size())),
				"cache updates must accept bounded text without a terminating zero");
			source.assign(source.size(), 'x');
			metadata.assign(metadata.size(), 'x');
			type.assign(type.size(), 'x');
		}
		Require(!cache.Update(fileId, 90, sourcePath, revision, metadataFilename, revision, assetInfoType),
			"cache entries must own their text after the input buffers change and expire");
		Require(cache.Update(fileId, 91, std::string(sourcePath), revision,
			std::string(metadataFilename), revision, std::string(assetInfoType)),
			"temporary text must be copied into the updated cache entry");
		Require(!cache.Update(fileId, 91, sourcePath, revision, metadataFilename, revision, assetInfoType),
			"temporary owners must not affect a subsequent identical update");
		Require(!cache.Update(fileId, 91, {}, revision, metadataFilename, revision, assetInfoType) &&
			!cache.Contains(fileId), "an empty source view must retain invalid-update removal behavior");
	}

	void TestPruneRemovesOnlyEntriesOutsideTheCommittedGeneration()
	{
		TestAssetCache cache;
		const FileId liveFileId = MakeFileId("{ASSET-CACHE-PRUNE-LIVE}");
		const FileId staleFileId = MakeFileId("{ASSET-CACHE-PRUNE-STALE}");
		Require(cache.Update(liveFileId, 10, "/workspace/Content/Live.mat", MakeRevision()),
			"the live entry should populate the cache");
		Require(cache.Update(staleFileId, 20, "/workspace/Content/Stale.mat", MakeRevision()),
			"the stale entry should populate the cache");

		TSet<FileId> liveAssetIds;
		liveAssetIds.Insert(liveFileId);
		Require(cache.Prune(liveAssetIds),
			"pruning a committed generation should report removed stale entries");
		Require(cache.Contains(liveFileId),
			"pruning must preserve entries from the committed registry generation");
		Require(!cache.Contains(staleFileId),
			"pruning must remove entries absent from the committed registry generation");
		Require(!cache.Prune(liveAssetIds),
			"pruning an already synchronized cache should be a no-op");
	}

	void TestRestoreChangesOnlyAssetImportTime()
	{
		TestAssetCache cache;
		const FileId fileId = MakeFileId("{ASSET-CACHE-RUNTIME-METADATA}");
		TempDirectory directory("restore-import-time");
		const std::filesystem::path sourcePath = directory.Path("Content/Test.mat");
		const std::filesystem::path metadataPath = directory.Path("Content/Test.mat.asset");
		WriteFile(sourcePath, "source");
		WriteFile(metadataPath, "metadata");
		FileRevision sourceRevision;
		Require(Utils::TryGetFileRevision(sourcePath.string(), sourceRevision),
			"the source revision fixture should be readable");
		Require(cache.Update(fileId, 123, sourcePath.string(), sourceRevision),
			"asset import state should populate the cache");

		TestAssetInfo info;
		info.Configure(fileId, sourcePath, metadataPath);
		info.SetProcessingTimes(0, 456);
		Require(cache.RestoreAssetImportTime(&info, sourceRevision),
			"matching file id and source path should restore the asset import time");
		Require(info.GetAssetImportTime() == 123,
			"the persisted asset import time should be restored");
		Require(info.GetRuntimeMetadataLoadTime() == 456,
			"restoring the asset cache must not change runtime metadata load time");
	}

	void TestAssetImportCacheAndRuntimeMetadataExpiration()
	{
		TempDirectory directory("import-and-runtime-metadata");
		const std::filesystem::path sourcePath = directory.Path("Content/Test.mat");
		const std::filesystem::path metadataPath = directory.Path("Content/Test.mat.asset");
		WriteFile(sourcePath, "source");
		WriteFile(metadataPath, "metadata");

		const auto initialTime = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(20);
		std::filesystem::last_write_time(sourcePath, initialTime);
		std::filesystem::last_write_time(metadataPath, initialTime);

		TestAssetInfo info;
		info.Configure(MakeFileId("{ASSET-CACHE-FILESYSTEM}"), sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		TestAssetCache cache;
		Require(cache.Update(&info), "the initial asset import state should populate the cache");
		Require(!cache.IsExpired(&info), "an unchanged source file should remain current in the cache");

		WriteFile(sourcePath, "source-v2");
		std::filesystem::last_write_time(sourcePath, initialTime + std::chrono::seconds(2));
		Require(cache.IsExpired(&info), "a newer source file should expire the cache");
		Require(!cache.Update(&info),
			"cache update must not acknowledge a source revision that AssetInfo did not process");
		Require(cache.IsExpired(&info),
			"a rejected acknowledgement must preserve the previous cache revision");
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		Require(cache.Update(&info), "the asset import watermark should advance");
		Require(!cache.IsExpired(&info), "the processed source version should become current");

		const auto backdatedTime = initialTime - std::chrono::seconds(2);
		WriteFile(sourcePath, "source-v3");
		std::filesystem::last_write_time(sourcePath, backdatedTime);
		Require(cache.IsExpired(&info),
			"a backdated same-size content change must expire the cache");
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());
		Require(cache.Update(&info),
			"a successfully processed backdated revision should update the cache");
		Require(!cache.IsExpired(&info),
			"the acknowledged backdated revision should become current");

		WriteFile(sourcePath, "source-v4");
		std::filesystem::last_write_time(sourcePath, backdatedTime);
		Require(!cache.IsExpired(&info),
			"a same-timestamp same-size edit remains current without content hashing");
		Require(!cache.Update(&info),
			"a same-timestamp source revision should remain unchanged");
		const std::time_t importedSourceTime = info.GetAssetImportTime();

		std::filesystem::last_write_time(metadataPath, initialTime + std::chrono::seconds(4));
		Require(!cache.IsExpired(&info),
			"metadata changes must not participate in persisted asset cache expiration");
		Require(info.IsMetaExpired(),
			"a newer metadata file must remain detectable through runtime AssetInfo state");
		Require(!cache.Update(&info),
			"an unloaded metadata change must not advance the persisted lazy index");
		info.SetProcessingTimes(
			importedSourceTime,
			info.GetMetaLastModificationTime());
		Require(!info.IsMetaExpired(),
			"advancing runtime metadata load time should acknowledge the loaded metadata");
		Require(cache.Update(&info),
			"the loaded metadata revision should advance the persisted v1 lazy index");

		std::filesystem::remove(metadataPath);
		Require(info.IsMetaExpired(), "a missing metadata file should expire runtime AssetInfo state");
		Require(!cache.IsExpired(&info),
			"missing metadata must not be represented as a persisted cache timestamp or path");
		Require(!cache.Update(&info),
			"missing metadata must not advance or remove the last loaded v1 index state");
		Require(!cache.IsExpired(&info),
			"runtime metadata validity must remain independent from persisted source import state");
	}

	void TestRemovingFailedProcessingWatermarkForcesRetry()
	{
		TestAssetCache cache;
		const FileId fileId = MakeFileId("{ASSET-CACHE-FAILED-PROCESSING}");
		TempDirectory directory("failed-processing-retry");
		const std::filesystem::path sourcePath =
			directory.Path("Content/Retry.glb");
		const std::filesystem::path metadataPath =
			directory.Path("Content/Retry.glb.asset");
		WriteFile(sourcePath, "model-source");
		WriteFile(metadataPath, "metadata");

		FileRevision sourceRevision;
		Require(
			Utils::TryGetFileRevision(
				sourcePath.string(),
				sourceRevision),
			"failed-processing source revision fixture must be readable");
		Require(
			cache.Update(
				fileId,
				123,
				sourcePath.string(),
				sourceRevision),
			"a successful processing watermark must initially populate the cache");

		TestAssetInfo info;
		info.Configure(fileId, sourcePath, metadataPath);
		info.SetProcessingTimes(0, 0);
		Require(
			cache.RestoreAssetImportTime(&info, sourceRevision),
			"the previous successful processing watermark must restore before failure");

		cache.Remove(fileId);
		Require(
			!cache.Contains(fileId),
			"a failed processing attempt must invalidate the persisted source watermark");
		Require(
			!cache.RestoreAssetImportTime(&info, sourceRevision),
			"an invalidated watermark must not suppress processing after restart");
		Require(
			cache.IsExpired(&info),
			"the unchanged source must remain expired until processing succeeds again");
	}

	void TestInvalidatedProcessingWatermarkPersistsAcrossCacheInstances()
	{
		TempDirectory directory("persisted-failed-processing-retry");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		const FileId fileId =
			MakeFileId("{ASSET-CACHE-PERSISTED-FAILED-PROCESSING}");
		const std::filesystem::path sourcePath =
			workspaceContext.GetContent() / "Retry.glb";
		const std::filesystem::path metadataPath =
			workspaceContext.GetContent() / "Retry.glb.asset";
		WriteFile(sourcePath, "model-source");
		WriteFile(metadataPath, "metadata");

		TestAssetInfo info;
		info.Configure(fileId, sourcePath, metadataPath);
		info.SetProcessingTimes(
			info.GetAssetLastModificationTime(),
			info.GetMetaLastModificationTime());

		AssetCache seededCache;
		seededCache.Initialize(workspaceContext);
		Require(
			seededCache.Update(&info),
			"the successful source watermark should populate the configured cache");
		Require(
			seededCache.SaveCache(),
			"the successful source watermark should persist");

		AssetCache loadedCache;
		loadedCache.Initialize(workspaceContext);
		Require(
			loadedCache.Contains(fileId),
			"a second cache instance should load the successful source watermark");

		AssetRegistry registry(workspaceContext);
		const AssetRegistry::AssetProcessingToken token =
			registry.BeginAssetProcessing(&info);
		Require(
			static_cast<bool>(token),
			"the persisted source should begin retry-safe processing");
		registry.CompleteAssetProcessing(token, false);

		AssetCache restartedCache;
		restartedCache.Initialize(workspaceContext);
		Require(
			!restartedCache.Contains(fileId),
			"a cache instance created after invalidation must not restore the source watermark");
		Require(
			restartedCache.IsExpired(&info),
			"the unchanged source should require retry after persisted invalidation");
	}

	void TestAssetProcessingSuccessAndStaleCompletionContract()
	{
		TempDirectory directory("asset-processing-completion");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		const FileId fileId =
			MakeFileId("{ASSET-PROCESSING-COMPLETION}");
		const std::filesystem::path sourcePath =
			workspaceContext.GetContent() / "Completion.raw";
		const std::filesystem::path metadataPath =
			workspaceContext.GetContent() / "Completion.raw.asset";
		WriteFile(sourcePath, "source");
		WriteFile(metadataPath, "metadata");

		TestAssetInfo info;
		info.Configure(fileId, sourcePath, metadataPath);
		AssetRegistry registry(workspaceContext);

		const AssetRegistry::AssetProcessingToken first =
			registry.BeginAssetProcessing(&info);
		Require(
			static_cast<bool>(first),
			"a readable source should begin processing");
		registry.CompleteAssetProcessing(first, true);
		Require(
			!registry.IsAssetExpired(&info),
			"a successful completion should acknowledge its exact source revision");

		const AssetRegistry::AssetProcessingToken stale =
			registry.BeginAssetProcessing(&info);
		const AssetRegistry::AssetProcessingToken current =
			registry.BeginAssetProcessing(&info);
		Require(
			static_cast<bool>(stale) && static_cast<bool>(current) &&
				stale.m_generation != current.m_generation,
			"consecutive processing attempts should receive distinct generations");
		registry.CompleteAssetProcessing(stale, true);
		Require(
			registry.IsAssetExpired(&info),
			"a stale completion must not acknowledge the current processing attempt");
		registry.CompleteAssetProcessing(current, true);
		Require(
			!registry.IsAssetExpired(&info),
			"the current successful completion should acknowledge its source revision");
	}

	void TestTargetedAssetUpdateScopeAndFailureContract()
	{
		TempDirectory directory("targeted-asset-update");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteTargetedUpdateFixture(workspaceContext);

		AssetRegistry registry(workspaceContext);
		TargetedUpdateAssetInfoHandler handler;
		RecordingTargetedUpdateListener listener;
		handler.Subscribe(&listener);
		RegisterTargetedUpdateHandler(registry, handler);
		Require(
			registry.ScanContentFolder() &&
				registry.CompleteScanProcessing(),
			"the targeted update fixture should load");

		const FileId primaryId =
			MakeFileId("{TARGETED-UPDATE-PRIMARY}");
		const FileId secondaryId =
			MakeFileId("{TARGETED-UPDATE-SECONDARY}");
		auto* primaryInfo = registry.GetAssetInfoPtr<
			TargetedUpdateAssetInfo*>(primaryId);
		auto* secondaryInfo = registry.GetAssetInfoPtr<
			TargetedUpdateAssetInfo*>(secondaryId);
		Require(
			primaryInfo != nullptr && secondaryInfo != nullptr,
			"both AssetInfos sharing one source should be registered");

		listener.Clear();
		RewriteFileWithNewRevision(
			workspaceContext.GetContent() / "Shared.raw.asset",
			"fileId: '{TARGETED-UPDATE-PRIMARY}'\n"
			"filename: Shared.raw\n"
			"testValue: 11\n");
		Require(
			registry.UpdateAsset(primaryId),
			"a valid metadata-only targeted update should succeed");
		Require(
			listener.m_updatedFileIds ==
				Sailor::TVector<FileId>{ primaryId } &&
				listener.m_expirationFlags ==
					Sailor::TVector<bool>{ true },
			"metadata-only updates must notify exactly the requested AssetInfo");
		Require(
			primaryInfo->GetTestValue() == 11 &&
				secondaryInfo->GetTestValue() == 2,
			"metadata-only updates must not mutate a sibling AssetInfo");

		listener.Clear();
		Require(
			registry.UpdateAsset(primaryId) &&
				listener.m_updatedFileIds.IsEmpty(),
			"an already-current targeted asset should be a successful no-op");

		RewriteFileWithNewRevision(
			workspaceContext.GetContent() / "Shared.raw",
			"shared-source-v2");
		Require(
			registry.UpdateAsset(primaryId),
			"a shared source update should succeed for its whole AssetInfo family");
		Require(
			listener.m_updatedFileIds ==
				Sailor::TVector<FileId>{ primaryId, secondaryId } &&
				listener.m_expirationFlags ==
					Sailor::TVector<bool>{ true, true },
			"a changed source must notify every AssetInfo that references it");
		Require(
			!primaryInfo->IsAssetExpired() &&
				!secondaryInfo->IsAssetExpired() &&
				!registry.IsAssetExpired(primaryInfo) &&
				!registry.IsAssetExpired(secondaryInfo),
			"the shared source family should commit one current revision");

		listener.Clear();
		RewriteFileWithNewRevision(
			workspaceContext.GetContent() / "Shared.raw2.asset",
			"fileId: '{TARGETED-UPDATE-SECONDARY}'\n"
			"filename: Shared.raw\n"
			"testValue: invalid\n");
		Require(
			!registry.UpdateAsset(secondaryId),
			"an invalid targeted metadata reload must report failure");
		Require(
			secondaryInfo->GetTestValue() == 2 &&
				listener.m_updatedFileIds.IsEmpty(),
			"a rejected targeted reload must preserve the live AssetInfo");
		Require(
			!registry.UpdateAsset(
				MakeFileId("{TARGETED-UPDATE-UNKNOWN}")),
			"an unregistered FileId must report targeted update failure");
	}

	void TestTargetedAssetUpdateCoalescesCurrentProcessing()
	{
		TempDirectory directory("targeted-processing-coalescing");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteTargetedUpdateFixture(workspaceContext);

		AssetRegistry registry(workspaceContext);
		TargetedUpdateAssetInfoHandler handler;
		RecordingTargetedUpdateListener listener;
		handler.Subscribe(&listener);
		RegisterTargetedUpdateHandler(registry, handler);
		Require(
			registry.ScanContentFolder() &&
				registry.CompleteScanProcessing(),
			"the targeted processing fixture should load");

		const FileId primaryId =
			MakeFileId("{TARGETED-UPDATE-PRIMARY}");
		AssetInfoPtr primaryInfo = registry.GetAssetInfoPtr(primaryId);
		Require(
			primaryInfo != nullptr,
			"the targeted processing fixture should expose its primary AssetInfo");
		listener.Clear();

		const AssetRegistry::AssetProcessingToken activeToken =
			registry.BeginAssetProcessing(primaryInfo);
		Require(
			static_cast<bool>(activeToken),
			"the targeted asset should begin asynchronous processing");
		Require(
			registry.UpdateAsset(primaryId) &&
				listener.m_updatedFileIds.IsEmpty(),
			"a duplicate targeted request must coalesce with current processing");

		registry.CompleteAssetProcessing(activeToken, false);
		AssetRegistry::AssetProcessingToken retryToken;
		listener.m_onUpdate =
			[&](AssetInfoPtr assetInfo, bool bWasExpired)
			{
				Require(
					bWasExpired,
					"a rejected processing attempt must remain expired for retry");
				retryToken = registry.BeginAssetProcessing(assetInfo);
				Require(
					static_cast<bool>(retryToken),
					"the rejected processing attempt should start a new generation");
				registry.CompleteAssetProcessing(retryToken, true);
			};
		Require(
			registry.UpdateAsset(primaryId),
			"a rejected processing attempt should be retried by a targeted update");
		Require(
			retryToken &&
				retryToken.m_generation != activeToken.m_generation &&
				listener.m_updatedFileIds ==
					Sailor::TVector<FileId>{ primaryId },
			"the retry must publish one new processing generation");
	}

	void TestTargetedAssetUpdateCompletion()
	{
		TempDirectory directory("targeted-update-completion");
		const auto context = CreateWorkspaceContext(directory);
		WriteTargetedUpdateFixture(context);
		AssetRegistry registry(context);
		TargetedUpdateAssetInfoHandler handler;
		RegisterTargetedUpdateHandler(registry, handler);
		Require(registry.ScanContentFolder() && registry.CompleteScanProcessing(), "seed targeted completion fixture");

		const FileId primaryId = MakeFileId("{TARGETED-UPDATE-PRIMARY}");
		const FileId secondaryId = MakeFileId("{TARGETED-UPDATE-SECONDARY}");
		const auto primary = registry.GetAssetInfoPtr(primaryId);
		const auto secondary = registry.GetAssetInfoPtr(secondaryId);
		TMap<FileId, AssetRegistry::AssetProcessingToken> tokens;
		RecordingTargetedUpdateListener listener;
		listener.m_onUpdate = [&](AssetInfoPtr info, bool expired)
		{
			Require(expired, "updated fixture assets must require processing");
			tokens[info->GetFileId()] = registry.BeginAssetProcessing(info);
			Require(static_cast<bool>(tokens[info->GetFileId()]), "targeted work must capture its source revision");
		};
		handler.Subscribe(&listener);

		TVector<AssetInfoPtr> affectedAssets;
		RewriteFileWithNewRevision(context.GetContent() / "Shared.raw.asset",
			"fileId: '{TARGETED-UPDATE-PRIMARY}'\nfilename: Shared.raw\ntestValue: 11\n");
		Require(registry.UpdateAsset(primaryId, affectedAssets) && affectedAssets.Num() == 1 &&
			affectedAssets[0] == primary && !registry.CompleteAssetUpdate(affectedAssets),
			"accepting a metadata update must not report its pending importer work as complete");
		registry.CompleteAssetProcessing(tokens[primaryId], false);
		Require(!registry.CompleteAssetUpdate(affectedAssets), "a failure after acceptance must fail update completion");
		const auto rejected = tokens[primaryId];
		Require(registry.UpdateAsset(primaryId, affectedAssets) && tokens[primaryId].m_generation != rejected.m_generation,
			"a rejected targeted update must start fresh importer work on retry");
		registry.CompleteAssetProcessing(tokens[primaryId], true);
		Require(registry.CompleteAssetUpdate(affectedAssets), "successful retry must complete the original update scope");

		RewriteFileWithNewRevision(context.GetContent() / "Shared.raw", "shared-source-v2");
		Require(registry.UpdateAsset(primaryId, affectedAssets) && affectedAssets.Num() == 2 &&
			affectedAssets[0] == primary && affectedAssets[1] == secondary,
			"a source update must retain both affected AssetInfos until completion");
		registry.CompleteAssetProcessing(tokens[primaryId], true);
		Require(!registry.IsAssetExpired(primary) && !registry.CompleteAssetUpdate(affectedAssets),
			"finishing the primary asset must not hide pending work for its shared-source sibling");
		registry.CompleteAssetProcessing(tokens[secondaryId], false);
		Require(!registry.CompleteAssetUpdate(affectedAssets), "a failed sibling must fail the whole source update");

		TVector<AssetInfoPtr> metadataAssets;
		RewriteFileWithNewRevision(context.GetContent() / "Shared.raw.asset",
			"fileId: '{TARGETED-UPDATE-PRIMARY}'\nfilename: Shared.raw\ntestValue: 12\n");
		Require(registry.UpdateAsset(primaryId, metadataAssets) && metadataAssets.Num() == 1,
			"a later metadata-only update must not inherit an unrelated sibling failure");
		registry.CompleteAssetProcessing(tokens[primaryId], true);
		Require(registry.CompleteAssetUpdate(metadataAssets) && !registry.CompleteAssetUpdate(affectedAssets),
			"completion must use the affected assets from its own request");
		Require(registry.UpdateAsset(secondaryId, metadataAssets), "the failed sibling must remain retryable");
		registry.CompleteAssetProcessing(tokens[secondaryId], true);
		Require(registry.CompleteAssetUpdate(affectedAssets), "the shared source must become current after sibling repair");

		const size_t notifications = listener.m_updatedFileIds.Num();
		Require(registry.UpdateAsset(primaryId, metadataAssets) && registry.CompleteAssetUpdate(metadataAssets) &&
			listener.m_updatedFileIds.Num() == notifications, "a current asset must still complete without another reload");
		RewriteFileWithNewRevision(context.GetContent() / "Shared.raw", "changed after acknowledgement");
		Require(!registry.CompleteAssetUpdate(affectedAssets), "a later source edit must not be reported as processed");
		Require(!registry.UpdateAsset(MakeFileId("{TARGETED-UPDATE-UNKNOWN}"), affectedAssets) &&
			affectedAssets.IsEmpty() && !registry.CompleteAssetUpdate(affectedAssets),
			"an unknown target must clear the preceding update scope and cannot complete");
		handler.Unsubscribe(&listener);
	}

	void TestScanSourceRevisionCacheIsPhysicalAndPerScan()
	{
		TempDirectory directory("scan-source-revision-cache");
		const std::filesystem::path engineSource =
			directory.Path("Engine/Content/Shared.glb");
		const std::filesystem::path workspaceSource =
			directory.Path("Workspace/Content/Shared.glb");
		const std::filesystem::path missingSource =
			directory.Path("Workspace/Content/Missing.glb");
		WriteFile(engineSource, "engine-source");
		WriteFile(workspaceSource, "workspace-source-v1");
		std::error_code timestampError;
		std::filesystem::last_write_time(
			workspaceSource,
			std::filesystem::last_write_time(engineSource) + std::chrono::seconds(2),
			timestampError);
		Require(
			!timestampError,
			"the physical source fixture must use distinct file revisions");

		AssetScanSourceRevisionCache scanSnapshot;
		FileRevision engineRevision;
		FileRevision workspaceRevision;
		FileRevision memoizedWorkspaceRevision;
		FileRevision missingRevision;
		Require(
			scanSnapshot.TryGet(engineSource.generic_string(), engineRevision) &&
				scanSnapshot.TryGet(workspaceSource.generic_string(), workspaceRevision),
			"one scan should capture both physical mount sources");
		Require(
			engineRevision != workspaceRevision,
			"equal virtual paths in different mounts must keep independent physical revisions");
		Require(
			!scanSnapshot.TryGet(missingSource.generic_string(), missingRevision),
			"a missing source should be memoized as a failed scan observation");

		RewriteFileWithNewRevision(
			workspaceSource,
			"workspace-source-v2-with-another-size");
		WriteFile(missingSource, "appeared-during-scan");
		const std::filesystem::path equivalentWorkspacePath =
			workspaceSource.parent_path() / "." / workspaceSource.filename();
		Require(
			scanSnapshot.TryGet(
				equivalentWorkspacePath.generic_string(),
				memoizedWorkspaceRevision) &&
				memoizedWorkspaceRevision == workspaceRevision,
			"one scan should reuse its first source revision for equivalent physical paths");
		Require(
			!scanSnapshot.TryGet(missingSource.generic_string(), missingRevision),
			"a source that appears mid-scan should remain absent from that scan snapshot");
		std::string changedPath;
		Require(
			!scanSnapshot.ValidateAll(changedPath) &&
				!changedPath.empty(),
			"commit validation must reject a source snapshot changed during staging");

		AssetScanSourceRevisionCache nextScanSnapshot;
		FileRevision nextWorkspaceRevision;
		Require(
			nextScanSnapshot.TryGet(
				workspaceSource.generic_string(),
				nextWorkspaceRevision) &&
				nextWorkspaceRevision != workspaceRevision,
			"a new scan must observe a changed physical source revision");
		Require(
			nextScanSnapshot.TryGet(missingSource.generic_string(), missingRevision),
			"a new scan must retry a source that was missing from the previous snapshot");
	}

	void TestPostCallbackSourceMismatchInvalidatesPriorWatermark()
	{
		TempDirectory directory("post-callback-source-mismatch");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);
		const FileId fileId =
			MakeFileId("{ASSET-CACHE-IMPORT-CONTRACT}");
		const std::filesystem::path sourcePath =
			workspaceContext.GetContent() / "Retry.raw";

		{
			AssetRegistry registry(workspaceContext);
			TestAssetInfoHandler handler;
			RegisterRawHandler(registry, handler);
			Require(
				registry.ScanContentFolder(),
				"the initial source watermark should commit");
		}

		AssetCache initialCache;
		initialCache.Initialize(workspaceContext);
		Require(
			initialCache.Contains(fileId),
			"the initial scan should persist its source watermark");

		RewriteFileWithNewRevision(
			sourcePath,
			"source-v2-with-another-size");
		{
			AssetRegistry registry(workspaceContext);
			TestAssetInfoHandler handler;
			RecordingAssetListener listener;
			listener.m_onExpiredUpdate =
				[&](AssetInfoPtr)
				{
					RewriteFileWithNewRevision(
						sourcePath,
						"source-mutated-by-listener");
				};
			handler.Subscribe(&listener);
			RegisterRawHandler(registry, handler);
			Require(
				registry.ScanContentFolder(),
				"the registry generation should commit before the listener mutation is acknowledged");
			Require(
				!listener.m_events.IsEmpty() &&
					listener.m_events[0] == "update:true",
				"the changed source should dispatch an expired update");
		}

		AssetCache restartedCache;
		restartedCache.Initialize(workspaceContext);
		Require(
			!restartedCache.Contains(fileId),
			"a post-callback source mismatch must remove the prior cache watermark");
	}

	void TestRejectedBeginFailsScanAndResetsOnNextScan()
	{
		TempDirectory directory("rejected-begin-scan");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);

		AssetRegistry registry(workspaceContext);
		TestAssetInfoHandler handler;
		RegisterRawHandler(registry, handler);
		RecordingAssetListener listener;
		uint32_t scanIndex = 0;
		listener.m_onExpiredUpdate =
			[&](AssetInfoPtr info)
			{
				if (scanIndex == 0)
				{
					std::error_code removeError;
					std::filesystem::remove(
						info->GetAssetFilepath(),
						removeError);
					Require(
						!removeError,
						"the rejected Begin fixture source should be removable");
					Require(
						!registry.BeginAssetProcessing(info),
						"processing should reject a source removed before revision capture");
					return;
				}

				const AssetRegistry::AssetProcessingToken token =
					registry.BeginAssetProcessing(info);
				Require(
					static_cast<bool>(token),
					"the restored source should begin processing");
				registry.CompleteAssetProcessing(token, true);
			};
		handler.Subscribe(&listener);

		Require(
			registry.ScanContentFolder(),
			"the registry generation should commit before the processing callback is rejected");
		Require(
			!registry.CompleteScanProcessing(),
			"a rejected BeginAssetProcessing during scan must fail scan processing");

		WriteFile(
			workspaceContext.GetContent() / "Retry.raw",
			"source-restored");
		++scanIndex;
		Require(
			registry.ScanContentFolder(),
			"the next scan should accept the restored source");
		Require(
			registry.CompleteScanProcessing(),
			"scan processing failure state must reset for the next successful scan");
	}

	void TestSourceMutationDuringStagingPreservesPreviousGeneration()
	{
		TempDirectory directory("source-mutation-during-staging");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);
		const std::filesystem::path sourcePath =
			workspaceContext.GetContent() / "Retry.raw";

		AssetRegistry registry(workspaceContext);
		TestAssetInfoHandler handler;
		RegisterRawHandler(registry, handler);
		Require(
			registry.ScanContentFolder(),
			"the initial registry generation should commit");
		AssetInfoPtr previousInfo = registry.GetAssetInfoPtr(sourcePath.string());
		Require(previousInfo != nullptr,
			"the initial registry generation should expose the fixture asset");

		handler.m_onLoad = [&]()
			{
				RewriteFileWithNewRevision(
					sourcePath,
					"source-mutated-during-staging");
			};
		Require(
			!registry.ScanContentFolder(),
			"a source mutation during staging must reject the new generation");
		Require(
			registry.GetAssetInfoPtr(sourcePath.string()) == previousInfo,
			"a rejected staged generation must preserve the previous asset info");

		Require(
			registry.ScanContentFolder(),
			"the next stable scan should accept the changed source");
		Require(
			registry.GetAssetInfoPtr(sourcePath.string()) != nullptr,
			"the stable retry must publish the asset again");
	}

	void TestMetadataMutationDuringPreCommitWaitPreservesPreviousGeneration()
	{
		TempDirectory directory("metadata-mutation-during-pre-commit-wait");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);
		const std::filesystem::path sourcePath =
			workspaceContext.GetContent() / "Retry.raw";
		const std::filesystem::path metadataPath =
			workspaceContext.GetContent() / "Retry.raw.asset";

		bool bMetadataMutatedDuringWait = false;
		Tests::TaskTestApp app;
		auto& scheduler = app.GetScheduler();
		scheduler.AttachCurrentThreadAsMainThread();
		{
			AssetRegistry registry(workspaceContext, &scheduler);
			TestAssetInfoHandler handler;
			RegisterRawHandler(registry, handler);
			Require(
				registry.ScanContentFolder(),
				"the initial registry generation should commit");
			AssetInfoPtr previousInfo = registry.GetAssetInfoPtr(sourcePath.string());
			Require(previousInfo != nullptr,
				"the initial registry generation should expose the fixture asset");

			handler.m_onLoad = [&]()
				{
					Tasks::ITaskPtr mutationTask =
						TSharedPtr<TestMainThreadTask>::Make(
							[&]()
								{
									bMetadataMutatedDuringWait = true;
									RewriteFileWithNewRevision(
										metadataPath,
										"fileId: '{ASSET-CACHE-IMPORT-CONTRACT}'\n"
										"filename: Retry.raw\n"
										"testValue: 8\n"
										"lateValue: 1\n");
								});
					scheduler.Run(mutationTask);
					Require(!bMetadataMutatedDuringWait,
						"the metadata mutation must remain queued until the pre-commit wait");
				};

			Require(
				!registry.ScanContentFolder(),
				"a metadata mutation during the pre-commit wait must reject the new generation");
			Require(bMetadataMutatedDuringWait,
				"the metadata mutation must execute inside the pre-commit wait");
			Require(
				registry.GetAssetInfoPtr(sourcePath.string()) == previousInfo,
				"a rejected staged generation must preserve the previous asset info");

			Require(
				registry.ScanContentFolder(),
				"the next stable scan should accept the changed metadata");
			Require(
				registry.GetAssetInfoPtr(sourcePath.string()) != nullptr,
				"the stable retry must publish the asset again");
		}
	}

	void TestSynchronousFailedCompletionFailsScan()
	{
		TempDirectory directory("failed-completion-scan");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);

		AssetRegistry registry(workspaceContext);
		TestAssetInfoHandler handler;
		RegisterRawHandler(registry, handler);
		RecordingAssetListener listener;
		bool bSucceed = false;
		listener.m_onExpiredUpdate =
			[&](AssetInfoPtr info)
			{
				const AssetRegistry::AssetProcessingToken token =
					registry.BeginAssetProcessing(info);
				Require(
					static_cast<bool>(token),
					"the scan fixture should begin processing");
				registry.CompleteAssetProcessing(token, bSucceed);
			};
		handler.Subscribe(&listener);

		Require(
			registry.ScanContentFolder(),
			"the registry generation should commit before synchronous processing fails");
		Require(
			!registry.CompleteScanProcessing(),
			"a synchronous failed completion must fail scan processing");
		Require(
			registry.CompleteScanProcessing(),
			"the failed scan processing outcome should be consumed exactly once");

		bSucceed = true;
		Require(
			registry.ScanContentFolder(),
			"the retry scan should commit");
		Require(
			registry.CompleteScanProcessing(),
			"a successful retry should clear the previous scan failure outcome");
	}

	void TestSourceMutationRejectsCompletionAndFailsScan()
	{
		TempDirectory directory("source-mutation-scan");
		const Workspace::WorkspaceContext workspaceContext =
			CreateWorkspaceContext(directory);
		WriteScanAssetFixture(workspaceContext);

		AssetRegistry registry(workspaceContext);
		TestAssetInfoHandler handler;
		RegisterRawHandler(registry, handler);
		RecordingAssetListener listener;
		AssetInfoPtr processedInfo = nullptr;
		listener.m_onExpiredUpdate =
			[&](AssetInfoPtr info)
			{
				processedInfo = info;
				const AssetRegistry::AssetProcessingToken token =
					registry.BeginAssetProcessing(info);
				Require(
					static_cast<bool>(token),
					"the source mutation fixture should begin processing");
				RewriteFileWithNewRevision(
					info->GetAssetFilepath(),
					"source-mutated-after-begin");
				registry.CompleteAssetProcessing(token, true);
			};
		handler.Subscribe(&listener);

		Require(
			registry.ScanContentFolder(),
			"the registry generation should commit before source mutation is detected");
		Require(
			!registry.CompleteScanProcessing(),
			"a completion for a changed source revision must fail scan processing");
		Require(
			processedInfo != nullptr &&
				registry.IsAssetExpired(processedInfo),
			"a changed source completion must leave its watermark invalid for retry");

		AssetCache restartedCache;
		restartedCache.Initialize(workspaceContext);
		Require(
			!restartedCache.Contains(
				MakeFileId("{ASSET-CACHE-IMPORT-CONTRACT}")),
			"the rejected changed-source completion must remain invalid after cache reload");
	}

	void TestRuntimeMetadataFieldsAreIgnored()
	{
		const FileId parsedId = MakeFileId("{ASSET-CACHE-STRICT}");
		const std::string prefix =
			"assetCache:\n"
			"  assets:\n"
			"    '{ASSET-CACHE-STRICT}':\n"
			"      fileId: '{ASSET-CACHE-STRICT}'\n"
			"      assetImportTime: 1\n"
			"      sourcePath: '/workspace/Content/Test.mat'\n"
			"      sourceRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      metadataFilename: Test.mat.asset\n"
			"      metadataRevision:\n"
			"        modificationTimeNanoseconds: 1\n"
			"      assetInfoType: Sailor::MaterialAssetInfo\n";
		const std::string payloads[] =
		{
			prefix + "      metadataLoadTime: 2\n",
			prefix + "      metadataPath: '/workspace/Content/Test.mat.asset'\n",
			prefix +
				"      metadataLoadTime: 2\n"
				"      metadataPath: '/workspace/Content/Test.mat.asset'\n",
			prefix +
				"      unexpectedField: 3\n"
		};

		for (const std::string& payload : payloads)
		{
			auto destination = MakeCache(
				"{ASSET-CACHE-RETAINED}",
				"/workspace/Content/Retained.mat",
				6);
			std::string diagnostic;
			Require(TestAssetCache::TryDeserializeAssetCachePayload(payload, destination, diagnostic),
				"engine-generated cache payloads should ignore fields unknown to the current reader");
			Require(diagnostic.empty(), "ignored cache fields should not produce diagnostics");
			Require(destination.m_assets.Num() == 1 && destination.m_assets.ContainsKey(parsedId),
				"a valid decoded cache should replace the previous snapshot atomically");
			const std::string serialized = TestAssetCache::SerializeAssetCachePayload(destination);
			Require(serialized.find("metadataLoadTime") == std::string::npos &&
				serialized.find("metadataPath") == std::string::npos &&
				serialized.find("unexpectedField") == std::string::npos,
				"runtime-only and unknown fields should not be written back to the cache");
		}
	}

	void TestIoFailurePreservesTheExistingCacheFile()
	{
		using Status = Workspace::EWorkspaceCacheLoadStatus;
		Require(TestAssetCache::ShouldResetCacheFile(Status::Missing),
			"a missing cache should be initialized with a current envelope");
		Require(TestAssetCache::ShouldResetCacheFile(Status::StaleIdentity),
			"a stale cache should be invalidated");
		Require(TestAssetCache::ShouldResetCacheFile(Status::Corrupt),
			"a corrupt cache should be invalidated");
		Require(TestAssetCache::ShouldResetCacheFile(Status::UnsupportedVersion),
			"an unsupported cache should be invalidated");
		Require(!TestAssetCache::ShouldResetCacheFile(Status::IoFailure),
			"a transient I/O failure must preserve the existing cache file");
		Require(!TestAssetCache::ShouldResetCacheFile(Status::Loaded),
			"a loaded cache must not be reset");
		Require(!TestAssetCache::ShouldWriteCacheFile(false, false, true),
			"idle shutdown after an I/O failure must preserve the existing cache file");
		Require(!TestAssetCache::ShouldWriteCacheFile(false, true, true),
			"ordinary updates after an I/O failure must not authorize replacing unreadable storage");
		Require(TestAssetCache::ShouldWriteCacheFile(true, true, true),
			"an explicit forced rebuild may authorize replacing preserved cache storage");
		Require(TestAssetCache::ShouldWriteCacheFile(false, true, false),
			"a dirty cache without an I/O preservation barrier should be persisted");
	}

	void TestAssetProcessingTokenRejectsStaleCompletion()
	{
		AssetRegistry::AssetProcessingToken current;
		current.m_fileId = MakeFileId("{ASSET-PROCESSING-TOKEN}");
		current.m_sourceRevision = MakeRevision(123);
		current.m_sourcePath = "/workspace/Content/Retry.shader";
		current.m_assetImportTime = 10;
		current.m_generation = 2;
		Require(current.Matches(current),
			"an exact processing completion should match its current generation");

		AssetRegistry::AssetProcessingToken staleGeneration = current;
		staleGeneration.m_generation = 1;
		Require(!current.Matches(staleGeneration),
			"an older async completion must not acknowledge a newer generation");

		AssetRegistry::AssetProcessingToken staleRevision = current;
		staleRevision.m_sourceRevision = MakeRevision(124);
		Require(!current.Matches(staleRevision),
			"a completion for another source revision must remain pending for retry");

		AssetRegistry::AssetProcessingToken stalePath = current;
		stalePath.m_sourcePath = "/workspace/Content/Moved.shader";
		Require(!current.Matches(stalePath),
			"a completion for another source path must not acknowledge the current asset");

		AssetRegistry::AssetProcessingToken staleImportTime = current;
		staleImportTime.m_assetImportTime = 9;
		Require(!current.Matches(staleImportTime),
			"a completion for another source timestamp must not acknowledge the current asset");
	}
}

int main()
{
	try
	{
		TestTextureMipCache();
		TestCookedTextureTail();
		TestTextureBudget();
		TestTemporaryDirectoriesHaveIndependentOwnership();
		TestNewFileIdsUseCrossPlatformGuidFormatting();
		TestFileRevisionUsesOnlyTheFilesystemTimestamp();
		TestUtf8FileAccess();
		TestExpandedRevisionCacheIsRegeneratedAtVersionOne();
		TestPayloadRoundTrip();
		TestEmptyPayloadRoundTrip();
		TestPreV1PayloadIsRejected();
		TestV2EnvelopeIsResetInsteadOfMigrated();
		for (bool bLazy : { false, true })
		{
			TestBorrowedContentPaths(bLazy);
			TestUtf8RegistryPaths(bLazy);
			TestScanListenerBatchBoundary(bLazy);
			TestScanBatchesProcessingCheckpoints(bLazy, false);
			TestScanBatchesProcessingCheckpoints(bLazy, true);
			TestScanCheckpointFailureCanBeRetried(bLazy, true);
			TestScanCheckpointFailureCanBeRetried(bLazy, false);
			TestCompletedScanRevisionMustStillMatch(bLazy, false);
			TestCompletedScanRevisionMustStillMatch(bLazy, true);
		}
		TestLazyScanDefersUnchangedMetadataMaterialization();
		TestLazyScanLoadsOnlyNewSecondaryMetadata();
		TestScanCanonicalizesUuidMetadataIdentity();
		TestCorruptPayloadDoesNotPartiallyPublish();
		TestMismatchedEntryIdentityIsCorrupt();
		TestDirectDeserializeDoesNotThrowOnCorruptData();
		TestEntryDeserializeDoesNotThrow();
		TestEveryAssetInfoSerializerWritesItsConcreteType();
		TestGeneratedGlbMetadataUsesTypedDefaults();
		TestMetadataSavePublishesCompleteState();
		TestMetadataSerializationFailurePreservesTheFile();
		TestBlockedMetadataSaveCanBeRetried();
		TestReadOnlyMetadataCannotBeSaved();
		TestImportAndUpdateCallbackContract();
		TestImportNeverOverwritesExistingMetadata();
		TestRejectedReloadRestoresTheLiveAsset();
		TestModelMetadataReloadMatchesFreshLoad();
		TestTypedMetadataReloadDefaults<TextureAssetInfo, TextureAssetInfoHandler>("Ship.glb", "Ship.color.asset",
			YAML::Load("glbTextureIndex: 4\nbShouldGenerateMips: false\nbShouldKeepCpuBuffers: true\n"));
		TestTypedMetadataReloadDefaults<AnimationAssetInfo, AnimationAssetInfoHandler>("Ship.glb", "Ship.crew.asset",
			YAML::Load("animationIndex: 3\nskinIndex: 2\n"));
		TestTypedMetadataReloadDefaults<AudioAssetInfo, AudioAssetInfoHandler>("Sea.wav", "Sea.wav.asset",
			YAML::Load("stream: true\n"));
		TestRawEditDispatchesExpiredUpdateWithoutImport();
		TestMetadataEditDispatchesExpiredUpdateWithoutImport();
		TestConcurrentMetadataEditDoesNotAdvanceTheWatermark();
		TestUpdateTracksAssetImportStateAndPreservesDirtyState();
		TestUpdateCopiesBorrowedText();
		TestPruneRemovesOnlyEntriesOutsideTheCommittedGeneration();
		TestRestoreChangesOnlyAssetImportTime();
		TestRemovingFailedProcessingWatermarkForcesRetry();
		TestInvalidatedProcessingWatermarkPersistsAcrossCacheInstances();
		TestAssetProcessingSuccessAndStaleCompletionContract();
		TestTargetedAssetUpdateScopeAndFailureContract();
		TestTargetedAssetUpdateCoalescesCurrentProcessing();
		TestTargetedAssetUpdateCompletion();
		TestScanSourceRevisionCacheIsPhysicalAndPerScan();
		TestPostCallbackSourceMismatchInvalidatesPriorWatermark();
		TestSourceMutationDuringStagingPreservesPreviousGeneration();
		TestMetadataMutationDuringPreCommitWaitPreservesPreviousGeneration();
		TestRejectedBeginFailsScanAndResetsOnNextScan();
		TestSynchronousFailedCompletionFailsScan();
		TestSourceMutationRejectsCompletionAndFailsScan();
		TestAssetImportCacheAndRuntimeMetadataExpiration();
		TestRuntimeMetadataFieldsAreIgnored();
		TestIoFailurePreservesTheExistingCacheFile();
		TestAssetProcessingTokenRejectsStaleCompletion();
		std::cout << "Asset cache contract tests passed.\n";
		return 0;
	}
	catch (const std::exception& exception)
	{
		std::cerr << "Asset cache contract tests failed: " << exception.what() << '\n';
		return 1;
	}
}
