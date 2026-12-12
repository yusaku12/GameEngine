#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Diagnostics\GpuProfiler.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Vegetation\TerrainVegetation.h"
#include "Terrain\Geometry\TerrainLod.h"
#include "Terrain\Geometry\TerrainChunks.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include "Terrain\Material\TerrainMaterial.h"

namespace Engine
{
	/**
	 * @brief GPU-resident terrain grid and optional generated chunk/LOD indices for direct renderer use.
	 * @details Published in COMMON after compute completion; buffer reads on the direct queue use implicit promotion.
	 */
	struct TerrainGpuMeshData
	{
		/** @brief GPU record stride shared with TerrainTopologyTypes.hlsli. */
		static constexpr std::uint32_t CHUNK_METADATA_STRIDE = 104;
		std::shared_ptr<DX12Resource> resource;
		D3D12_VERTEX_BUFFER_VIEW vertexBufferView{};
		D3D12_INDEX_BUFFER_VIEW indexBufferView{};
		std::uint32_t vertexCount = 0;
		std::uint32_t indexCount = 0;
		std::uint32_t gridWidth = 0;
		/** @brief Settings used to generate vertex positions and weights. */
		TerrainMeshSettings meshSettings;
		TerrainMaterialSettings materialSettings;
		/** @brief Conservative local bounds for the complete GPU terrain. */
		AABB localBounds{};
		/** @brief Applied view-independent LOD recipe for GPU draw preparation. */
		TerrainLodSettings lodSettings;
		std::shared_ptr<DX12Resource> chunkIndexResource;
		/** @brief Number of GPU chunk records, independent of CPU compatibility views. */
		std::uint32_t chunkCount = 0;
		/** @brief Per-chunk index views for CPU model compatibility, when available. */
		D3D12_INDEX_BUFFER_VIEW chunkDrawIndexBufferView{};
		/** @brief Immutable 104-byte GPU chunk records shared by generation and visibility shaders. */
		std::shared_ptr<const DX12Resource> chunkMetadataResource;
		/** @brief GPU height input retained independently of the generated vertex/index resource. */
		std::shared_ptr<const TerrainGpuHeightData> heights;
		/** @brief Optional 32-byte GPU grid erosion totals. Explicit diagnostics only; absent on ordinary rebuilds. */
		std::shared_ptr<const DX12Resource> erosionBudget;
	};

	/** @brief Previous immutable grid and inclusive changed height rectangle for a partial mesh build. */
	struct TerrainGpuMeshUpdate
	{
		std::shared_ptr<const TerrainGpuMeshData> previous;
		TerrainSculptBounds changed;
	};

	/** @brief Chunk/LOD settings appended to mesh generation before its single compute submission. */
	struct TerrainGpuTopologySettings
	{
		TerrainChunkSettings chunks;
		TerrainLodSettings lod;
	};

	class Heightmap;
	struct ModelResource;
	struct TerrainMeshSettings;
	struct TerrainMaterialSettings;
	enum class TerrainGenerationStage;
	struct TerrainGpuMetrics;
	struct TerrainErosionSettings;
	class TerrainBuildOperation;
	class TerrainBuildExecution;
	struct TerrainBuildRequest;

	/**
	 * @brief Builds the complete terrain grid and layer weights on an independent compute queue.
	 * @thread_safety Builds are serialized. Initialization and shutdown require external exclusion;
	 * the terrain worker must be joined before shutdown.
	 */
	class TerrainGpuMesh final
	{
	public:
		GE_DISABLE_COPY_AND_MOVE(TerrainGpuMesh);
		/** @brief Returns the shared terrain mesh compute backend. */
		static TerrainGpuMesh& instance();
		/** @brief Creates the pipeline and compute queue on the renderer device. */
		bool initialize(ID3D12Device& device);
		/** @brief Waits for submitted work before releasing GPU resources. */
		bool shutdown();
		/** @brief Reports whether the renderer initialized this backend, including a failed submission state. */
		bool isInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }
		/** @brief Reports whether all optional deterministic GPU vegetation pipelines are available. */
		bool isVegetationAvailable() const noexcept { return m_vegetationAvailable.load(std::memory_order_acquire); }

		/**
		 * @brief Explicit synchronous CPU compatibility snapshot, separate from normal GPU generation/rendering.
		 * @return False on logged failure; destination remains unchanged.
		 * @thread_safety Thread-safe; serialized with terrain compute work.
		 */
		bool readVegetationSnapshot(const TerrainGpuVegetationPlacement& source, TerrainVegetationPlacement& destination);
		/**
		 * @brief Records a GPU-only build and suspends until final validation is readable without CPU fence waiting.
		 * @details Request/output/context must live until completion; a null context waits synchronously.
		 * Never resume on another thread.
		 * @thread_safety Start and resume on the same thread; serialized with other backend calls.
		 */
		TerrainBuildOperation generateOperation(TerrainBuildRequest& request,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, bool& modified, TerrainBuildExecution* execution,
			const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics);
		/** @brief Resumable vegetation generation; a null context preserves the synchronous compatibility API. */
		TerrainBuildOperation generateVegetationOperation(const std::shared_ptr<const TerrainGpuHeightData>& heights,
			const TerrainMeshSettings& mesh, const TerrainVegetationSettings& settings,
			TerrainGpuVegetationPlacement& destination, const std::atomic<bool>* cancelled, TerrainGpuMetrics* metrics,
			TerrainBuildExecution* execution);
		/**
		 * @brief Generates a GPU-resident grid and optionally reads back a compatibility model.
		 * @details GPU weights are authoritative, including narrow slope bands; the CPU snapshot retains them unchanged.
		 * When requested, a 64-byte vertex snapshot is read back; UVs, skinning defaults and indices are reconstructed.
		 * GPU-only bounds conservatively cover normalized heights [0,1] using mesh settings without scanning CPU samples.
		 * Appended topology uses the same command list and submission; only final validation waits on the CPU.
		 * @param heights Normalized CPU samples; ignored for canonical GPU reuse when both CPU snapshots are disabled.
		 * @param mesh Validated terrain dimensions and UV repeats.
		 * @param material Validated automatic layer settings.
		 * @param destination CPU model, or bounds-only result when cpuSnapshot is false; replaced only on success.
		 * @param gpuDestination GPU buffers, replaced only on success.
		 * @param cancelled Optional cancellation flag; submitted work is drained before returning.
		 * @param stage Optional progress sink.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param gpuSamples Optional retained normalized GPU heights; mesh may use a different height transform.
		 * @param cpuSnapshot Whether to read back the compatibility model.
		 * @param update Optional previous immutable mesh and exact changed-height bounds; incompatible inputs fail.
		 * @param cpuHeightSnapshot Whether CPU heights are required; false with cpuSnapshot false enables canonical GPU reuse.
		 * @param topology Optional topology appended before submission; requires cpuSnapshot false.
		 * @param erosion Optional grid solver between heights and mesh; requires GPU-only snapshots and combined topology.
		 * @return True on success, false on logged failure or cancellation.
		 */
		bool generate(const Heightmap& heights, const TerrainMeshSettings& mesh,
			const TerrainMaterialSettings& material, ModelResource& destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination,
			const std::atomic<bool>* cancelled = nullptr, std::atomic<TerrainGenerationStage>* stage = nullptr,
			TerrainGpuMetrics* metrics = nullptr, const TerrainGpuHeightData* gpuSamples = nullptr,
			bool cpuSnapshot = true, const TerrainGpuMeshUpdate* update = nullptr, bool cpuHeightSnapshot = true,
			const TerrainGpuTopologySettings* topology = nullptr, const TerrainErosionSettings* erosion = nullptr);
		/**
		 * @brief Reads a validated CPU snapshot of an immutable GPU height generation.
		 * @param gpu Completed GPU height generation, retained by the caller until this call returns.
		 * @param destination Replaced only on success.
		 * @param metrics Optional accumulator for the completed readback.
		 * @return True on success; invalid data and synchronization failures are logged.
		 * @thread_safety Serialized with terrain compute builds. This call blocks its caller.
		 */
		bool readHeightSnapshot(const TerrainGpuHeightData& gpu, Heightmap& destination,
			TerrainGpuMetrics* metrics = nullptr);
		/**
		 * @brief Generates chunk bounds, crack-free LODs and global draw indices on GPU.
		 * @details When requested, CPU chunk models mirror GPU topology for compatibility APIs.
		 * GPU metadata is validated via a small status readback. CPU metadata is created only for a CPU snapshot.
		 * @param model Complete generated grid when cpuSnapshot is true, otherwise a bounds-only result.
		 * Replaced by chunk snapshots or a bounds-only result, respectively.
		 * @param gpu Matching unpublished GPU mesh, receives retained GPU index views.
		 * @param chunks Validated chunk settings.
		 * @param lod Validated LOD settings.
		 * @param metadata Receives row-major chunk bounds and coordinates when cpuSnapshot is true, otherwise empty.
		 * @param snapshot Receives matching LOD ranges when cpuSnapshot is true, otherwise an empty snapshot.
		 * @param cancelled Optional cancellation flag.
		 * @param metrics Optional readback metrics accumulator.
		 * @param cpuSnapshot Whether to read back indices and build compatibility chunk meshes.
		 * @return False on logged failure or cancellation.
		 */
		bool generateChunks(ModelResource& model, TerrainGpuMeshData& gpu,
			const TerrainChunkSettings& chunks, const TerrainLodSettings& lod,
			std::vector<TerrainChunk>& metadata, TerrainLodSnapshot& snapshot,
			const std::atomic<bool>* cancelled = nullptr, TerrainGpuMetrics* metrics = nullptr,
			bool cpuSnapshot = true);
		/**
		 * @brief Reads an immutable GPU topology snapshot on explicit CPU request.
		 * @param gpu Applied GPU terrain with completed topology.
		 * @param chunks Applied chunk settings.
		 * @param metadata Receives validated row-major chunk bounds and coordinates.
		 * @param snapshot Receives validated LOD ranges.
		 * @return True on success; outputs remain unchanged on logged failure.
		 * @thread_safety Serialized with terrain compute builds; caller must retain gpu during the call.
		 */
		bool readChunkMetadata(const TerrainGpuMeshData& gpu, const TerrainChunkSettings& chunks,
			std::vector<TerrainChunk>& metadata, TerrainLodSnapshot& snapshot);
	private:
		TerrainGpuMesh() = default;
		bool drain(TerrainGpuMetrics* metrics = nullptr);
		TerrainBuildOperation generateSculptOperation(const TerrainGpuHeightData& source, const TerrainSculptStroke& stroke,
			const TerrainMeshSettings& mesh, const TerrainMaterialSettings& material, const TerrainGpuTopologySettings& topology,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, bool& modified,
			const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
			const std::shared_ptr<const TerrainGpuMeshData>& previous, TerrainBuildExecution* execution);
		bool recordChunks(const TerrainGpuMeshData& gpu, const TerrainChunkSettings& chunks,
			const TerrainLodSettings& lod, bool cpuSnapshot, const TerrainGpuHeightData* sculptSource = nullptr,
			const TerrainSculptBounds* sculptBounds = nullptr, bool erosion = false);
		bool initializeErosion(ID3D12Device& device);
		bool recordErosion(ID3D12Resource& source, std::uint32_t width, std::uint32_t height,
			const TerrainMeshSettings& mesh, const TerrainErosionSettings& settings, const std::atomic<bool>* cancelled);
		bool recordErosionValidation();
		bool validateTopology(TerrainGpuMetrics* metrics, bool* modified = nullptr);
		bool publishTopology(TerrainGpuMeshData& gpu, const TerrainLodSettings& lod);
		bool recordSculpt(const TerrainGpuHeightData& source, const TerrainMeshSettings& mesh,
			const TerrainSculptStroke& stroke, const std::atomic<bool>* cancelled);
		bool recordSculptStamp(std::uint32_t width, std::uint32_t height, const TerrainMeshSettings& mesh,
			const TerrainSculptStroke& stroke, std::size_t index, const TerrainSculptBounds& bounds,
			D3D12_GPU_VIRTUAL_ADDRESS originalSamples);
		bool recordSculptComparison(const TerrainGpuMeshData& gpu, const TerrainGpuHeightData& source,
			const TerrainSculptBounds& bounds);
		TerrainBuildOperation generateInternal(const Heightmap* heights, const TerrainNoiseSettings* noise, bool flat,
			const TerrainMeshSettings& settings, const TerrainMaterialSettings& material, ModelResource* destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled,
			std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
			const TerrainGpuHeightData* gpuSamples, bool cpuSnapshot, const TerrainGpuMeshUpdate* update, bool cpuHeightSnapshot,
			const TerrainGpuTopologySettings* topology, const TerrainSculptStroke* sculpt = nullptr, bool* modified = nullptr,
			const TerrainErosionSettings* erosion = nullptr, TerrainBuildExecution* execution = nullptr);
		Microsoft::WRL::ComPtr<ID3D12Device> m_device;
		DX12CommandQueue m_queue;
		DX12Fence m_fence;
		DX12CommandList m_commands;
		DX12ComputePipeline m_pipeline;
		DX12ComputePipeline m_chunkPipeline;
		DX12ComputePipeline m_indexPipeline;
		DX12ComputePipeline m_vegetationPipeline;
		std::array<DX12ComputePipeline, 6> m_vegetationPlacementPipelines;
		std::vector<std::shared_ptr<DX12Resource>> m_vegetationPendingResources;
		DX12ComputePipeline m_sculptPipeline;
		DX12ComputePipeline m_sculptPreparePipeline;
		DX12ComputePipeline m_sculptComparePipeline;
		DX12ComputePipeline m_sculptInfluencePipeline;
		std::array<DX12ComputePipeline, 9> m_erosionPipelines;
		std::array<std::unique_ptr<DX12Resource>, 6> m_erosionScratch;
		std::shared_ptr<DX12Resource> m_erosionOutput, m_erosionBudget;
		std::unique_ptr<DX12Resource> m_erosionStatus;
		DX12GpuProfiler m_noiseProfiler;
		DX12GpuProfiler m_meshProfiler;
		DX12GpuProfiler m_vegetationProfiler;
		DX12GpuProfiler m_erosionProfiler;
		bool m_noiseProfilingAvailable = false;
		bool m_meshProfilingAvailable = false;
		bool m_vegetationProfilingAvailable = false;
		bool m_erosionProfilingAvailable = false;
		std::shared_ptr<DX12Resource> m_output;
		std::shared_ptr<const DX12Resource> m_input;
		std::shared_ptr<DX12Resource> m_previousInput;
		DX12Resource m_snapshot;
		std::shared_ptr<DX12Resource> m_chunkMetadata;
		std::shared_ptr<DX12Resource> m_chunkOutput;
		DX12Resource m_topologyStatus;
		DX12UploadBuffer m_topologyStatusUpload;
		DX12UploadBuffer m_samples;
		DX12UploadBuffer m_axes;
		DX12UploadBuffer m_layers;
		DX12ReadbackBuffer m_readback;
		TerrainGpuNoiseRecording m_noise;
		DX12ReadbackBuffer m_vegetationReadback;
		std::shared_ptr<DX12Resource> m_sculptOutput;
		DX12Resource m_sculptSnapshot;
		DX12Resource m_sculptInfluence;
		std::mutex m_mutex;
		std::atomic<bool> m_initialized{ false };
		std::atomic<bool> m_available{ false };
		std::atomic<bool> m_vegetationAvailable{ false };
		bool m_submitted = false;
		std::uint64_t m_pendingFence = 0;
	};
}
