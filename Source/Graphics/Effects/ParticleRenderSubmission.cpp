#include "Pch.h"
#include "Graphics\Effects\ParticleRenderSubmission.h"
#include "Assets\Effects\ParticleBandAppearanceSerialization.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	namespace
	{
		bool isFinite(const Vector3& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
		}

		bool isFinite(const Vector4& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y)
				&& std::isfinite(value.z) && std::isfinite(value.w);
		}

		bool isFinite(const Matrix& value) noexcept
		{
			const std::array elements{
				value._11, value._12, value._13, value._14,
				value._21, value._22, value._23, value._24,
				value._31, value._32, value._33, value._34,
				value._41, value._42, value._43, value._44,
			};
			return std::all_of(elements.begin(), elements.end(),
				[](const float element) { return std::isfinite(element); });
		}

		bool validColor(const Vector4& color) noexcept
		{
			return isFinite(color) && color.x >= 0.0f && color.x <= 100.0f
				&& color.y >= 0.0f && color.y <= 100.0f && color.z >= 0.0f && color.z <= 100.0f
				&& color.w >= 0.0f && color.w <= 1.0f;
		}
	}

	ParticleRenderSubmissionQueue& ParticleRenderSubmissionQueue::instance() noexcept
	{
		static ParticleRenderSubmissionQueue queue;
		return queue;
	}

	bool ParticleRenderSubmissionQueue::submitRibbons(const std::span<const ParticleRenderRibbon> ribbons)
	{
		if (ribbons.empty())
			return true;

		std::size_t ribbonPointCount = 0;
		for (const ParticleRenderRibbon& ribbon : ribbons)
		{
			if (ribbon.points.size() < 2 || ribbon.points.size() > 256
				|| !isParticleBlendModeValid(ribbon.blendMode)
				|| !ParticleBandAppearanceData::isValid(ribbon.appearance)
				|| !std::isfinite(ribbon.playbackTime) || ribbon.playbackTime < 0.0
				|| ribbon.points.size() > MAX_RENDER_RIBBON_POINTS - ribbonPointCount)
			{
				LOG_ERROR("[ParticleEffect] Render submission contains invalid ribbon data.");
				return false;
			}
			ribbonPointCount += ribbon.points.size();
			for (const ParticleRenderRibbonPoint& point : ribbon.points)
				if (!isFinite(point.position) || !validColor(point.color)
					|| !std::isfinite(point.width) || point.width <= 0.0f || point.width > 10000.0f)
				{
					LOG_ERROR("[ParticleEffect] Render submission contains an invalid ribbon point.");
					return false;
				}
		}

		std::vector<ParticleRenderRibbon> ribbonCopies;
		try
		{
			ribbonCopies.assign(ribbons.begin(), ribbons.end());
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to copy submitted ribbon geometry.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Submitted ribbon geometry exceeds vector capacity.");
			return false;
		}

		const std::scoped_lock lock(m_mutex);
		if (ribbons.size() > MAX_RENDER_RIBBONS
			- std::min(m_pendingRibbons.size(), MAX_RENDER_RIBBONS))
		{
			LOG_ERROR("[ParticleEffect] Render ribbon budget of {} was exceeded.", MAX_RENDER_RIBBONS);
			return false;
		}
		std::size_t pendingRibbonPoints = 0;
		for (const auto& ribbon : m_pendingRibbons)
			pendingRibbonPoints += ribbon.points.size();
		if (ribbonPointCount > MAX_RENDER_RIBBON_POINTS
			- std::min(pendingRibbonPoints, MAX_RENDER_RIBBON_POINTS))
		{
			LOG_ERROR("[ParticleEffect] Render ribbon point budget of {} was exceeded.", MAX_RENDER_RIBBON_POINTS);
			return false;
		}
		try
		{
			const auto ribbonCount = m_pendingRibbons.size() + ribbons.size();
			if (ribbonCount > m_pendingRibbons.capacity())
				m_pendingRibbons.reserve(std::min(MAX_RENDER_RIBBONS,
					std::max(ribbonCount, m_pendingRibbons.capacity() * 2)));
			m_pendingRibbons.insert(m_pendingRibbons.end(),
				std::make_move_iterator(ribbonCopies.begin()), std::make_move_iterator(ribbonCopies.end()));
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate render submission storage.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Render submission exceeds the maximum capacity.");
			return false;
		}
		return true;
	}

	bool ParticleRenderSubmissionQueue::submitGpuEmitter(const ParticleGpuEmitterSubmission& emitter)
	{
		const auto& window = emitter.emission;
		const auto& settings = emitter.settings;
		if (!ParticleBandAppearanceData::isValid(settings.trailAppearance))
		{
			LOG_ERROR("[ParticleEffect] GPU trail appearance is invalid.");
			return false;
		}
		const bool spawning = window.maySpawn(settings) || emitter.motion.distance > 0.0f;
		const bool meshShape = settings.shape == ParticleEmissionShape::MeshSurface
			|| settings.shape == ParticleEmissionShape::MeshVertex
			|| settings.shape == ParticleEmissionShape::SkinnedSurface
			|| settings.shape == ParticleEmissionShape::SkinnedVertex;
		const bool skinnedShape = settings.shape == ParticleEmissionShape::SkinnedSurface
			|| settings.shape == ParticleEmissionShape::SkinnedVertex;
		if (emitter.id == 0 || settings.shape > ParticleEmissionShape::SkinnedVertex
			|| emitter.settings.maxParticles == 0
			|| emitter.settings.maxParticles > ParticleRenderSubmissionQueue::MAX_RENDER_GPU_PARTICLES
			|| !std::isfinite(emitter.settings.emissionRate) || emitter.settings.emissionRate < 0.0f
			|| emitter.settings.emissionRate > 10000.0f
			|| !std::isfinite(emitter.deltaTime) || emitter.deltaTime < 0.0f
			|| !std::isfinite(emitter.playbackTime) || emitter.playbackTime < 0.0
			|| emitter.deltaTime > 0.25f || !std::isfinite(window.activeTime)
			|| window.activeTime < 0.0f || window.activeTime > emitter.deltaTime
			|| !std::isfinite(window.delay) || window.delay < 0.0 || window.delay > 3600.0
			|| !std::isfinite(settings.duration) || settings.duration < 0.0f || settings.duration > 3600.0f
			|| !std::isfinite(window.phase) || window.phase < 0.0 || window.phase > settings.duration
			|| !std::isfinite(window.endPhase) || window.endPhase < 0.0 || window.endPhase > settings.duration
			|| !std::isfinite(window.wraps) || window.wraps < 0.0 || std::floor(window.wraps) != window.wraps
			|| !std::isfinite(window.completeCycleTime) || window.completeCycleTime < 0.0
			|| window.completeCycleTime > emitter.deltaTime
			|| settings.bursts.size() > 32 || settings.emissionRateKeys.size() > 32
			|| !std::isfinite(settings.distancePerParticle) || settings.distancePerParticle < 0.0f
			|| (settings.distancePerParticle > 0.0f && settings.distancePerParticle < 0.0001f)
			|| settings.distancePerParticle > 10000.0f || !std::isfinite(settings.inheritVelocity)
			|| settings.inheritVelocity < 0.0f || settings.inheritVelocity > 4.0f
			|| !std::isfinite(emitter.motion.distance) || emitter.motion.distance < 0.0f
			|| (emitter.motion.distance > 0.0f && (emitter.deltaTime <= 0.0f || settings.distancePerParticle <= 0.0f))
			|| !isFinite(emitter.motion.segmentStartOffset) || !isFinite(emitter.motion.segmentDelta)
			|| !isFinite(emitter.motion.segmentStartOffset + emitter.motion.segmentDelta)
			|| !isFinite(emitter.motion.simulationVelocity)
			|| !isFinite(emitter.motion.simulationVelocity * settings.inheritVelocity)
			|| (spawning && meshShape && !emitter.emissionModel)
			|| (spawning && skinnedShape && !emitter.emissionPose)
			|| !isFinite(emitter.worldMatrix))
		{
			LOG_ERROR("[ParticleEffect] GPU emitter submission contains invalid state.");
			return false;
		}
		if (!settings.localSpace && (window.maySpawn(settings) || emitter.motion.distance > 0.0f))
		{
			const float determinant = emitter.worldMatrix.Determinant();
			if (!std::isfinite(determinant) || std::abs(determinant) < 1e-8f)
			{
				LOG_ERROR("[ParticleEffect] GPU world-space emission requires an invertible emitter transform.");
				return false;
			}
			const Matrix inverse = emitter.worldMatrix.Invert();
			const double inverseNormSquared =
				static_cast<double>(inverse._11) * inverse._11 + static_cast<double>(inverse._12) * inverse._12
				+ static_cast<double>(inverse._13) * inverse._13 + static_cast<double>(inverse._21) * inverse._21
				+ static_cast<double>(inverse._22) * inverse._22 + static_cast<double>(inverse._23) * inverse._23
				+ static_cast<double>(inverse._31) * inverse._31 + static_cast<double>(inverse._32) * inverse._32
				+ static_cast<double>(inverse._33) * inverse._33;
			if (!std::isfinite(inverseNormSquared) || inverseNormSquared > 25000000.0)
			{
				LOG_ERROR("[ParticleEffect] GPU world-space emission transform is too close to singular.");
				return false;
			}
			const double shapeExtent = std::max({ static_cast<double>(std::abs(settings.shapeRadius)),
				static_cast<double>(std::abs(settings.coneHeight)),
				static_cast<double>(std::abs(settings.boxExtents.x)), static_cast<double>(std::abs(settings.boxExtents.y)),
				static_cast<double>(std::abs(settings.boxExtents.z)) });
			const double matrixExtent = std::max({ std::abs(static_cast<double>(emitter.worldMatrix._11)),
				std::abs(static_cast<double>(emitter.worldMatrix._12)), std::abs(static_cast<double>(emitter.worldMatrix._13)),
				std::abs(static_cast<double>(emitter.worldMatrix._21)), std::abs(static_cast<double>(emitter.worldMatrix._22)),
				std::abs(static_cast<double>(emitter.worldMatrix._23)), std::abs(static_cast<double>(emitter.worldMatrix._31)),
				std::abs(static_cast<double>(emitter.worldMatrix._32)), std::abs(static_cast<double>(emitter.worldMatrix._33)) });
			const double safeMagnitude = static_cast<double>((std::numeric_limits<float>::max)()) / 16.0;
			if (!std::isfinite(shapeExtent) || matrixExtent > std::sqrt(safeMagnitude / 3.0)
				|| shapeExtent * matrixExtent > safeMagnitude
				|| std::abs(static_cast<double>(emitter.worldMatrix._41)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.worldMatrix._42)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.worldMatrix._43)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentStartOffset.x)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentStartOffset.y)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentStartOffset.z)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentDelta.x)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentDelta.y)) > safeMagnitude
				|| std::abs(static_cast<double>(emitter.motion.segmentDelta.z)) > safeMagnitude)
			{
				LOG_ERROR("[ParticleEffect] GPU world-space emission transform or shape is too large.");
				return false;
			}
		}
		const std::scoped_lock lock(m_mutex);
		const auto existing = std::find_if(m_pendingGpuEmitters.begin(), m_pendingGpuEmitters.end(),
			[&emitter](const ParticleGpuEmitterBatch& batch) { return batch.updates.front().id == emitter.id; });
		if (m_pendingGpuUpdateCount >= MAX_PENDING_GPU_UPDATES)
		{
			LOG_ERROR("[ParticleEffect] GPU update queue limit of {} was exceeded.", MAX_PENDING_GPU_UPDATES);
			return false;
		}
		const auto previousCapacity = existing == m_pendingGpuEmitters.end() ? 0u : existing->peakParticleCount;
		const auto newCapacity = std::max(previousCapacity, emitter.settings.maxParticles);
		const auto additionalCapacity = newCapacity - previousCapacity;
		if (additionalCapacity > MAX_RENDER_GPU_PARTICLES - m_pendingGpuParticleCapacity)
		{
			LOG_ERROR("[ParticleEffect] GPU particle slot budget of {} was exceeded.", MAX_RENDER_GPU_PARTICLES);
			return false;
		}
		const auto removed = std::find(m_removedGpuEmitters.begin(), m_removedGpuEmitters.end(), emitter.id);
		try
		{
			ParticleGpuEmitterSubmission update = emitter;
			if (removed != m_removedGpuEmitters.end())
				update.clear = true;
			if (existing != m_pendingGpuEmitters.end())
			{
				existing->updates.push_back(std::move(update));
				existing->peakParticleCount = newCapacity;
			}
			else
			{
				ParticleGpuEmitterBatch batch;
				batch.updates.push_back(std::move(update));
				batch.peakParticleCount = newCapacity;
				m_pendingGpuEmitters.push_back(std::move(batch));
			}
			++m_pendingGpuUpdateCount;
			m_pendingGpuParticleCapacity += additionalCapacity;
			if (removed != m_removedGpuEmitters.end())
				m_removedGpuEmitters.erase(removed);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to queue GPU emitter state.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU emitter queue exceeds vector capacity.");
			return false;
		}
		return true;
	}

	void ParticleRenderSubmissionQueue::removeGpuEmitter(const std::uint64_t id)
	{
		if (id == 0)
			return;
		const std::scoped_lock lock(m_mutex);
		const auto pending = std::find_if(m_pendingGpuEmitters.begin(), m_pendingGpuEmitters.end(),
			[id](const ParticleGpuEmitterBatch& batch) { return batch.updates.front().id == id; });
		if (pending != m_pendingGpuEmitters.end())
		{
			m_pendingGpuUpdateCount -= pending->updates.size();
			m_pendingGpuParticleCapacity -= pending->peakParticleCount;
			m_pendingGpuEmitters.erase(pending);
		}
		if (std::find(m_removedGpuEmitters.begin(), m_removedGpuEmitters.end(), id) == m_removedGpuEmitters.end())
		{
			try
			{
				m_removedGpuEmitters.push_back(id);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ParticleEffect] Failed to queue GPU emitter removal.");
				reportGpuFailure();
				return;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ParticleEffect] GPU emitter removal queue exceeds vector capacity.");
				reportGpuFailure();
				return;
			}
		}
	}

	void ParticleRenderSubmissionQueue::consume(std::vector<ParticleRenderRibbon>& ribbons,
		std::vector<ParticleGpuEmitterBatch>& gpuEmitters,
		std::vector<std::uint64_t>& removedGpuEmitters)
	{
		const std::scoped_lock lock(m_mutex);
		ribbons.clear();
		ribbons.swap(m_pendingRibbons);
		gpuEmitters.clear();
		gpuEmitters.swap(m_pendingGpuEmitters);
		m_pendingGpuUpdateCount = 0;
		m_pendingGpuParticleCapacity = 0;
		removedGpuEmitters.clear();
		removedGpuEmitters.swap(m_removedGpuEmitters);
	}

	void ParticleRenderSubmissionQueue::clear() noexcept
	{
		const std::scoped_lock lock(m_mutex);
		m_pendingRibbons.clear();
		m_pendingGpuEmitters.clear();
		m_pendingGpuUpdateCount = 0;
		m_pendingGpuParticleCapacity = 0;
		m_removedGpuEmitters.clear();
		for (auto& failures : m_failedResources)
			failures.clear();
		m_gpuStatistics = {};
	}

	void ParticleRenderSubmissionQueue::publishGpuStatistics(const ParticleGpuStatistics statistics)
	{
		const std::scoped_lock lock(m_mutex);
		m_gpuStatistics = statistics;
	}

	ParticleGpuStatistics ParticleRenderSubmissionQueue::gpuStatistics()
	{
		const std::scoped_lock lock(m_mutex);
		return m_gpuStatistics;
	}

	void ParticleRenderSubmissionQueue::setResourceFailed(const std::filesystem::path& path,
		const ParticleResourceKind kind, const bool failed)
	{
		const std::scoped_lock lock(m_mutex);
		const auto index = static_cast<std::size_t>(kind);
		if (index >= m_failedResources.size())
		{
			LOG_ERROR("[ParticleEffect] Invalid particle resource diagnostic kind.");
			return;
		}
		auto& failures = m_failedResources[index];
		if (failed)
			failures.insert(path);
		else
			failures.erase(path);
	}

	bool ParticleRenderSubmissionQueue::resourceFailed(const std::filesystem::path& path, const ParticleResourceKind kind)
	{
		const std::scoped_lock lock(m_mutex);
		const auto index = static_cast<std::size_t>(kind);
		if (index >= m_failedResources.size())
		{
			LOG_ERROR("[ParticleEffect] Invalid particle resource diagnostic kind.");
			return true;
		}
		return m_failedResources[index].contains(path);
	}
}