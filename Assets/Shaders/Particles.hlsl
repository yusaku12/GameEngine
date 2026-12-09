cbuffer ParticleConstants : register(b0)
{
    row_major float4x4 viewProjection;
};

cbuffer ParticleAppearance : register(b1)
{
    uint appearance;
    uint particleSamplerDescriptorIndex;
    uint particleTextureDescriptorIndex;
    uint sceneDepthDescriptorIndex;
    uint secondaryTextureDescriptorIndex;
    uint maskTextureDescriptorIndex;
    uint distortionTextureDescriptorIndex;
    uint sceneColorDescriptorIndex;
};

cbuffer ParticleDepthConstants : register(b2)
{
    row_major float4x4 inverseViewProjection;
    float4 depthViewport;
    float4 depthRange;
    float4 cameraForward;
};

cbuffer ParticleSoftConstants : register(b3)
{
    float softDistance;
};

cbuffer ParticleDistortionConstants : register(b4)
{
    float uvDistortion;
};

cbuffer ParticleRefractionConstants : register(b5)
{
    float refractionPixels;
};

struct GpuParticleState
{
    float4 positionAge;
    float4 velocityLifetime;
    float4 startColor;
    float4 endColor;
    float4 sizeRotation;
    uint4 randomData; // Flipbook seed, Trail slot + 1, curve version + 1, curve set
    float4 evaluatedColor;
    float4 evaluatedSize; // size, width, height, birth width scale
    float4 evaluatedVelocity; // effective local velocity, birth height scale
};

static const uint gpuParticleStride = 144;
RWStructuredBuffer<GpuParticleState> simulationParticles : register(u0);
RWByteAddressBuffer simulationTrails : register(u4);
RWByteAddressBuffer simulationScheduler : register(u5);
ByteAddressBuffer lifetimeCurves : register(t15);

cbuffer GpuSimulationSettings : register(b13)
{
    row_major float4x4 trailWorld;
    float4 trailSettings; // lifetime, width, minimum distance, blend mode
    uint2 curveBirth; // version + 1, number of sets
    float2 birthSizeScale;
    float4 emissionSettings; // active time, fixed rate, cycle duration, complete cycle time
    float4 emissionPhases;
    float2 emissionDelay;
    float emissionTailTime;
    uint emissionWraps;
    uint4 emissionHeader; // table offset, rate keys, bursts, initial count + flag
    float3 motionStartOffset;
    float motionDistance;
    float3 motionDelta;
    float distanceSpacing;
    float3 emitterVelocity;
    float velocityInheritance;
    uint4 emissionMesh; // geometry SRV, area-tree UAV, vertex count, triangle count
    uint4 emissionMeshLayout; // node matrix offset, pose offset, tree leaf count, skinned
    uint4 trailStyle; // birth appearance version
};

static const uint trailPointCapacity = 32;
static const float gpuParticleSlotLimit = 131072.0f; // MAX_RENDER_GPU_PARTICLES
static const uint trailPointBytes = 32;
static const uint trailHeaderBytes = 32;
static const uint trailStride = trailHeaderBytes + (trailPointCapacity + 1) * trailPointBytes;
static const uint trailReset = 1u;
static const uint trailAgePass = 2u;
static const uint emissionSchedulePass = 4u;
static const uint worldSimulation = 8u;
static const uint emissionAreaLeavesPass = 16u;
static const uint emissionAreaReducePass = 32u;

struct GpuTrailPoint { float4 positionAge; float4 color; };
struct GpuTrailHeader
{
    uint first, count, attached, blend;
    float lifetime, width, minDistance;
    uint padding;
};

cbuffer GpuSimulation : register(b0)
{
    uint4 simulationHeader; // capacity, clear particles, clear scheduler, clear distance remainder
    float4 simulationTiming;
    float4 simulationSpeedShape;
    uint simulationShape;
    float3 simulationBoxExtents;
    float4 simulationDirection;
    float4 simulationGravityDrag;
    float4 simulationSizeRange;
    float4 simulationStartColor;
    float4 simulationEndColor;
    float4 simulationInitialColorMin;
    float4 simulationInitialColorMax;
    float4 simulationRotation;
    uint4 simulationFlags;
};

uint hashRandom(inout uint state)
{
    state ^= state >> 16;
    state *= 0x7feb352d;
    state ^= state >> 15;
    state *= 0x846ca68b;
    state ^= state >> 16;
    return state;
}

float randomUnit(inout uint state)
{
    return (hashRandom(state) >> 8) * (1.0f / 16777216.0f);
}

static const uint curveColor = 0, curveSize = 1, curveWidth = 2, curveHeight = 3;
static const uint curveSpeed = 4, curveAngularSpeed = 5, curveAcceleration = 6;
static const uint curveVelocity = 7, curveGravity = 8, curveDrag = 9;
static const uint curveSetWords = 11;
static const uint curveKeyWords = 5;

struct LifetimeCurveSet
{
    uint baseWord, setWord;
    bool smooth;
};

LifetimeCurveSet loadLifetimeCurveSet(uint2 selection)
{
    LifetimeCurveSet set = (LifetimeCurveSet)0;
    if (selection.x != 0)
    {
        set.baseWord = lifetimeCurves.Load((selection.x - 1) * 4);
        set.setWord = set.baseWord + selection.y * curveSetWords;
        set.smooth = lifetimeCurves.Load(set.setWord * 4) != 0;
    }
    return set;
}

float4 sampleLifetimeCurve(LifetimeCurveSet set, uint track, float age, float4 fallback)
{
    if (set.setWord == 0)
        return fallback;
    const uint descriptor = lifetimeCurves.Load((set.setWord + 1 + track) * 4);
    const uint count = descriptor & 255;
    if (count == 0)
        return fallback;
    const uint first = (set.baseWord + (descriptor >> 8)) * 4;
    const uint stride = curveKeyWords * 4;
    uint lo = 0, hi = count - 1;
    if (age <= asfloat(lifetimeCurves.Load(first)) || count == 1)
        return asfloat(lifetimeCurves.Load4(first + 4));
    if (age >= asfloat(lifetimeCurves.Load(first + hi * stride)))
        return asfloat(lifetimeCurves.Load4(first + hi * stride + 4));
    while (hi - lo > 1)
    {
        const uint mid = (lo + hi) / 2;
        if (age < asfloat(lifetimeCurves.Load(first + mid * stride)))
            hi = mid;
        else
            lo = mid;
    }
    const uint a = first + lo * stride;
    const uint b = first + hi * stride;
    const float lower = asfloat(lifetimeCurves.Load(a));
    const float upper = asfloat(lifetimeCurves.Load(b));
    const float t = saturate((age - lower) / (upper - lower));
    return lerp(asfloat(lifetimeCurves.Load4(a + 4)), asfloat(lifetimeCurves.Load4(b + 4)),
        set.smooth ? t * t * (3.0f - 2.0f * t) : t);
}

void evaluateParticleAppearance(inout GpuParticleState particle, LifetimeCurveSet curves)
{
    const float age = saturate(particle.positionAge.w / particle.velocityLifetime.w);
    particle.evaluatedColor = sampleLifetimeCurve(curves, curveColor, age, lerp(particle.startColor, particle.endColor, age));
    particle.evaluatedSize.xyz = float3(
        sampleLifetimeCurve(curves, curveSize, age, lerp(particle.sizeRotation.x, particle.sizeRotation.y, age)).x,
        sampleLifetimeCurve(curves, curveWidth, age, 1.0f).x * particle.evaluatedSize.w,
        sampleLifetimeCurve(curves, curveHeight, age, 1.0f).x * particle.evaluatedVelocity.w);
    particle.evaluatedVelocity.xyz = (particle.velocityLifetime.xyz
        + sampleLifetimeCurve(curves, curveVelocity, age, 0.0f).xyz)
        * sampleLifetimeCurve(curves, curveSpeed, age, 1.0f).x;
}

void integrateParticle(inout GpuParticleState particle, LifetimeCurveSet curves, float delta)
{
    // Match the CPU's integration step for curved motion without changing the existing emission schedule.
    while (delta > 0.0f)
    {
        const float step = curves.setWord != 0 ? min(delta, 1.0f / 60.0f) : delta;
        const float age = saturate((particle.positionAge.w + step * 0.5f) / particle.velocityLifetime.w);
        const float gravity = sampleLifetimeCurve(curves, curveGravity, age, 1.0f).x;
        const float drag = sampleLifetimeCurve(curves, curveDrag, age, 1.0f).x;
        const float3 acceleration = sampleLifetimeCurve(curves, curveAcceleration, age, 0.0f).xyz;
        const float3 velocity = sampleLifetimeCurve(curves, curveVelocity, age, 0.0f).xyz;
        const float speed = sampleLifetimeCurve(curves, curveSpeed, age, 1.0f).x;
        const float angularSpeed = sampleLifetimeCurve(curves, curveAngularSpeed, age, 1.0f).x;
        particle.velocityLifetime.xyz += (simulationGravityDrag.xyz * gravity + acceleration) * step;
        particle.velocityLifetime.xyz *= exp(-simulationGravityDrag.w * drag * step);
        particle.positionAge.xyz += (particle.velocityLifetime.xyz + velocity) * (step * speed);
        particle.sizeRotation.z += particle.sizeRotation.w * angularSpeed * step;
        particle.positionAge.w += step;
        delta -= step;
    }
}

float3 randomDirection(inout uint state)
{
    const float z = randomUnit(state) * 2.0f - 1.0f;
    const float angle = randomUnit(state) * 6.28318530718f;
    const float radial = sqrt(max(0.0f, 1.0f - z * z));
    return float3(radial * cos(angle), radial * sin(angle), z);
}

uint trailPointAddress(uint base, uint index)
{
    return base + trailHeaderBytes + index * trailPointBytes;
}

void appendTrailPoint(uint base, inout GpuTrailHeader header, GpuTrailPoint samplePoint)
{
    if (header.count == trailPointCapacity)
    {
        header.first = (header.first + 1) % trailPointCapacity;
        --header.count;
    }
    simulationTrails.Store<GpuTrailPoint>(trailPointAddress(base,
        (header.first + header.count++) % trailPointCapacity), samplePoint);
}

void advanceTrail(uint base, inout GpuTrailHeader header, float delta)
{
    if (delta <= 0.0f)
        return;
    for (uint i = 0; i < header.count; ++i)
    {
        const uint address = trailPointAddress(base, (header.first + i) % trailPointCapacity) + 12;
        simulationTrails.Store(address, asuint(asfloat(simulationTrails.Load(address)) + delta));
    }
    while (header.count != 0 && asfloat(simulationTrails.Load(
        trailPointAddress(base, header.first) + 12)) >= header.lifetime)
    {
        header.first = (header.first + 1) % trailPointCapacity;
        --header.count;
    }
}

void updateTrail(uint base, inout GpuTrailHeader header, GpuTrailPoint tip, bool detach)
{
    if (header.count == 0)
        appendTrailPoint(base, header, tip);
    else
    {
        const uint lastAddress = trailPointAddress(base, (header.first + header.count - 1) % trailPointCapacity);
        const GpuTrailPoint last = simulationTrails.Load<GpuTrailPoint>(lastAddress);
        const float3 movement = tip.positionAge.xyz - last.positionAge.xyz;
        const float distanceSquared = dot(movement, movement);
        if (distanceSquared > 1e-10f && (detach || distanceSquared >= header.minDistance * header.minDistance))
            appendTrailPoint(base, header, tip);
        else if (detach)
            simulationTrails.Store<GpuTrailPoint>(lastAddress, tip);
    }
    simulationTrails.Store<GpuTrailPoint>(trailPointAddress(base, trailPointCapacity), tip);
    header.attached = detach ? 0u : 1u;
}

uint allocateTrail(uint capacity)
{
    const uint list = capacity * trailStride;
    uint index;
    simulationTrails.InterlockedAdd(list, 1, index);
    return index < simulationTrails.Load(list + 4)
        ? simulationTrails.Load(list + 8 + index * 4) + 1 : 0;
}

groupshared uint trailPrefix[64];

void ageTrailsAndBuildFreeList(uint lane)
{
    const uint capacity = simulationHeader.x;
    const uint list = capacity * trailStride;
    const uint chunk = (capacity + 63) / 64;
    const uint begin = lane * chunk;
    const uint end = min(begin + chunk, capacity);
    const bool reset = simulationHeader.y != 0 || (simulationFlags.w & trailReset) != 0;
    uint4 freeMask = 0;
    for (uint index = begin; index < end; ++index)
    {
        const uint base = index * trailStride;
        GpuTrailHeader header = (GpuTrailHeader)0;
        if (!reset)
        {
            header = simulationTrails.Load<GpuTrailHeader>(base);
            advanceTrail(base, header, simulationTiming.y);
        }
        if (header.attached == 0 && header.count == 0)
        {
            const uint bit = index - begin;
            freeMask[bit / 32] |= 1u << (bit % 32);
        }
        simulationTrails.Store<GpuTrailHeader>(base, header);
    }

    const uint freeCount = countbits(freeMask.x) + countbits(freeMask.y)
        + countbits(freeMask.z) + countbits(freeMask.w);
    trailPrefix[lane] = freeCount;
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint stride = 1; stride < 64; stride <<= 1)
    {
        const uint previous = lane >= stride ? trailPrefix[lane - stride] : 0u;
        GroupMemoryBarrierWithGroupSync();
        trailPrefix[lane] += previous;
        GroupMemoryBarrierWithGroupSync();
    }
    uint destination = trailPrefix[lane] - freeCount;
    for (uint word = 0; word < 4; ++word)
    {
        uint mask = freeMask[word];
        while (mask != 0)
        {
            simulationTrails.Store(list + 8 + destination++ * 4,
                begin + word * 32 + (uint)firstbitlow(mask));
            mask &= mask - 1;
        }
    }
    if (lane == 63)
        simulationTrails.Store2(list, uint2(0, trailPrefix[lane]));
}

GpuTrailPoint particleTrailPoint(GpuParticleState particle)
{
    GpuTrailPoint tip;
    tip.positionAge = float4((simulationFlags.w & worldSimulation) != 0
        ? particle.positionAge.xyz : mul(float4(particle.positionAge.xyz, 1.0f), trailWorld).xyz, 0.0f);
    tip.color = particle.evaluatedColor;
    return tip;
}

// A two-float expansion preserves event boundaries and fractional emission without FP64 support.
float2 emissionAdd(precise float2 a, precise float2 b)
{
    precise float sum = a.x + b.x;
    precise float part = sum - a.x;
    precise float error = ((a.x - (sum - part)) + (b.x - part)) + (a.y + b.y);
    precise float high = sum + error;
    return float2(high, (sum - high) + error);
}

float2 emissionProduct(precise float a, precise float b)
{
    precise float product = a * b;
    precise float splitA = a * 4097.0f;
    precise float highA = splitA - (splitA - a);
    precise float lowA = a - highA;
    precise float splitB = b * 4097.0f;
    precise float highB = splitB - (splitB - b);
    precise float lowB = b - highB;
    precise float error = ((highA * highB - product) + highA * lowB + lowA * highB) + lowA * lowB;
    return float2(product, error);
}

bool emissionBefore(float2 a, float2 b)
{
    return a.x < b.x || (a.x == b.x && a.y < b.y);
}

uint sampleBurstRange(inout uint random, uint size)
{
    const uint bits = hashRandom(random);
    return (((bits >> 16) * size) + (((bits & 65535u) * size) >> 16)) >> 16;
}

float2 integrateRateWindow(float2 phase, float span, float duration, float weight)
{
    if (span <= 0.0f)
        return 0.0f;
    const uint firstKey = emissionHeader.x;
    const float2 first = asfloat(lifetimeCurves.Load2(firstKey));
    float2 previous = float2(0, first.y);
    float left = -phase.x - phase.y;
    float2 total = 0.0f;
    for (uint i = 0; i <= emissionHeader.y; ++i)
    {
        const float2 next = i < emissionHeader.y
            ? asfloat(lifetimeCurves.Load2(firstKey + i * 8)) : float2(1, previous.y);
        const float2 relative = emissionAdd(emissionProduct(next.x, duration), -phase);
        const float right = relative.x + relative.y;
        const float begin = max(0.0f, left);
        const float end = min(span, right);
        if (end > begin)
        {
            const float length = right - left;
            const float midpoint = (begin - left) + (end - begin) * 0.5f;
            const float rate = lerp(previous.y, next.y, saturate(midpoint / length));
            total = emissionAdd(total, emissionProduct(rate, (end - begin) * weight));
        }
        if (right >= span)
            break;
        left = right;
        previous = next;
    }
    return total;
}

uint scheduledBurstCount(float2 phase, float2 endPhase, bool initial, bool active)
{
    const uint capacity = simulationHeader.x;
    uint count = initial ? min(emissionHeader.w & 0x7fffffffu, capacity) : 0;
    uint random = asuint(simulationTiming.x) ^ 0x6a09e667u;
    if (random == 0)
        random = 0x9e3779b9u;
    const float2 duration = float2(emissionSettings.z, 0);
    for (uint i = 0; i < emissionHeader.z && count < capacity; ++i)
    {
        const uint address = emissionHeader.x + emissionHeader.y * 8 + i * 24;
        const uint4 timing = lifetimeCurves.Load4(address);
        const uint2 range = lifetimeCurves.Load2(address + 16);
        const float probability = asfloat(timing.z);
        if (probability <= 0.0f || range.y == 0)
            continue;
        for (uint repeat = 0; repeat < timing.w && count < capacity; ++repeat)
        {
            float2 eventTime = emissionAdd(float2(asfloat(timing.x), 0),
                emissionProduct((float)repeat, asfloat(timing.y)));
            if (emissionBefore(duration, eventTime))
                eventTime = duration;
            uint occurrences = initial && repeat == 0 && asfloat(timing.x) == 0.0f ? 1u : 0u;
            if (active)
            {
                if (emissionWraps != 0 && !emissionBefore(eventTime, duration))
                    occurrences += emissionWraps;
                else
                    occurrences += (uint)max(0, (int)emissionWraps
                        + (int)!emissionBefore(endPhase, eventTime) - (int)!emissionBefore(phase, eventTime));
            }
            if (range.x == range.y && probability == 1.0f)
                count += min(occurrences, (capacity - count + range.x - 1) / range.x) * range.x;
            else
                for (uint event = 0; event < occurrences && count < capacity; ++event)
                {
                    if (probability < 1.0f && randomUnit(random) >= probability)
                        continue;
                    const uint size = range.y == range.x ? range.x
                        : range.x + sampleBurstRange(random, range.y - range.x + 1);
                    count += size;
                }
        }
    }
    return min(count, capacity);
}

uint scheduleDistanceEmission(bool reset, uint available, out float firstDistance)
{
    const float2 previous = reset || simulationHeader.w != 0
        ? 0.0f : asfloat(simulationScheduler.Load2(20));
    firstDistance = 0.0f;
    if (motionDistance <= 0.0f || distanceSpacing <= 0.0f)
    {
        simulationScheduler.Store2(20, asuint(previous));
        return 0;
    }

    const float spacing = distanceSpacing;
    firstDistance = max(0.0f, emissionAdd(float2(spacing, 0), -previous).x);
    float travel = motionDistance;
    // Reduce very large travel by exact powers of two before converting the quotient to an integer.
    // These removed intervals already exceed the entire slot budget.
    const float saturationDistance = spacing * gpuParticleSlotLimit;
    const bool saturated = travel >= saturationDistance;
    if (saturated)
    {
        while (travel >= saturationDistance)
        {
            // Both inputs are normal; subtract a multiple in (travel / 2, travel].
            const uint shift = (asuint(travel) >> 23) - (asuint(spacing) >> 23);
            float multiple = asfloat(asuint(spacing) + (shift << 23));
            if (multiple > travel)
                multiple *= 0.5f;
            travel -= multiple;
        }
    }
    const float2 total = emissionAdd(previous, float2(travel, 0));
    uint requested = (uint)floor(total.x / spacing);
    float2 remainder = emissionAdd(total, -emissionProduct((float)requested, spacing));
    if (requested != 0 && emissionBefore(remainder, 0.0f))
    {
        --requested;
        remainder = emissionAdd(remainder, float2(spacing, 0));
    }
    else if (!emissionBefore(remainder, float2(spacing, 0)))
    {
        ++requested;
        remainder = emissionAdd(remainder, float2(-spacing, 0));
    }
    simulationScheduler.Store2(20, asuint(remainder));
    return saturated ? available : min(requested, available);
}

void scheduleEmission()
{
    const bool reset = simulationHeader.z != 0;
    const uint cursor = reset ? 0u : simulationScheduler.Load(0) % simulationHeader.x;
    const float2 remainder = reset ? 0.0f : asfloat(simulationScheduler.Load2(12));
    const float2 afterDelay = emissionAdd(float2(simulationTiming.y, 0), -emissionDelay);
    const bool started = emissionBefore(0.0f, afterDelay);
    const float activeTime = started ? min(emissionSettings.x, afterDelay.x) : 0.0f;
    const bool initial = started && (emissionHeader.w & 0x80000000u) != 0;
    const float2 phase = emissionPhases.xy;
    const float2 endPhase = emissionPhases.zw;
    float2 integrated = 0.0f;
    if (activeTime > 0.0f)
    {
        if (emissionHeader.y == 0)
            integrated = emissionProduct(emissionSettings.y, activeTime);
        else if (emissionWraps == 0)
            integrated = integrateRateWindow(phase, activeTime, emissionSettings.z, 1.0f);
        else
        {
            integrated = integrateRateWindow(phase, emissionTailTime, emissionSettings.z, 1.0f);
            integrated = emissionAdd(integrated, integrateRateWindow(0.0f, endPhase.x, emissionSettings.z, 1.0f));
            integrated = emissionAdd(integrated, integrateRateWindow(0.0f, 1.0f, 1.0f, emissionSettings.w));
        }
    }
    const float2 total = emissionAdd(remainder, integrated);
    const float rounded = floor(total.x);
    const float whole = max(0.0f, rounded - (total.x == rounded && total.y < 0.0f ? 1.0f : 0.0f));
    const float2 next = emissionAdd(total, float2(-whole, 0));
    const uint bursts = initial || activeTime > 0.0f ? scheduledBurstCount(phase, endPhase, initial, activeTime > 0.0f) : 0;
    const uint timeCount = min((uint)whole + bursts, simulationHeader.x);
    float firstDistance;
    const uint distanceCount = scheduleDistanceEmission(reset, simulationHeader.x - timeCount, firstDistance);
    const uint count = timeCount + distanceCount;
    simulationScheduler.Store4(0, uint4((cursor + count) % simulationHeader.x, cursor, count, asuint(next.x)));
    simulationScheduler.Store(16, asuint(next.y));
    simulationScheduler.Store2(28, uint2(timeCount, asuint(firstDistance)));
}

float4x4 loadEmissionMatrix(ByteAddressBuffer source, uint address)
{
    return float4x4(asfloat(source.Load4(address)), asfloat(source.Load4(address + 16)),
        asfloat(source.Load4(address + 32)), asfloat(source.Load4(address + 48)));
}

float3 emissionVertex(ByteAddressBuffer geometry, uint index)
{
    const uint address = index * 48;
    float4 position = float4(asfloat(geometry.Load3(address)), 1.0f);
    const uint matrixIndex = geometry.Load(address + 12);
    if (emissionMeshLayout.w != 0)
    {
        const uint4 bones = min(geometry.Load4(address + 16), 255u);
        const float4 weights = asfloat(geometry.Load4(address + 32));
        const float totalWeight = dot(weights, 1.0f);
        if (totalWeight > 0.00001f)
        {
            const float4 normalized = weights / totalWeight;
            const row_major float4x4 skin = loadEmissionMatrix(lifetimeCurves, emissionMeshLayout.y + bones.x * 64) * normalized.x
                + loadEmissionMatrix(lifetimeCurves, emissionMeshLayout.y + bones.y * 64) * normalized.y
                + loadEmissionMatrix(lifetimeCurves, emissionMeshLayout.y + bones.z * 64) * normalized.z
                + loadEmissionMatrix(lifetimeCurves, emissionMeshLayout.y + bones.w * 64) * normalized.w;
            position = mul(position, skin);
        }
    }
    const row_major float4x4 node = loadEmissionMatrix(geometry, emissionMeshLayout.x + matrixIndex * 64);
    return mul(position, node).xyz;
}

uint3 emissionTriangle(ByteAddressBuffer geometry, uint triangleIndex)
{
    return geometry.Load3(emissionMesh.z * 48 + triangleIndex * 12);
}

[numthreads(64, 1, 1)]
void csSimulate(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint index = dispatchThreadId.x;
    if ((simulationFlags.w & emissionAreaLeavesPass) != 0)
    {
        if (index < emissionMeshLayout.z)
        {
            RWByteAddressBuffer tree = ResourceDescriptorHeap[emissionMesh.y];
            if (index == 0)
                tree.Store(0, 0);
            float area = (simulationShape == 5 || simulationShape == 7) ? 1.0f : 0.0f;
            if ((simulationShape == 4 || simulationShape == 6) && index < emissionMesh.w)
            {
                ByteAddressBuffer geometry = ResourceDescriptorHeap[emissionMesh.x];
                const uint3 indices = emissionTriangle(geometry, index);
                const float3 a = mul(float4(emissionVertex(geometry, indices.x), 1.0f), trailWorld).xyz;
                const float3 b = mul(float4(emissionVertex(geometry, indices.y), 1.0f), trailWorld).xyz;
                const float3 c = mul(float4(emissionVertex(geometry, indices.z), 1.0f), trailWorld).xyz;
                area = length(cross(b - a, c - a)) * 0.5f;
            }
            tree.Store((emissionMeshLayout.z + index) * 4, asuint(area));
        }
        return;
    }
    if ((simulationFlags.w & emissionAreaReducePass) != 0)
    {
        if (index < simulationHeader.x)
        {
            RWByteAddressBuffer tree = ResourceDescriptorHeap[emissionMesh.y];
            const uint parent = simulationHeader.y + index;
            const float left = asfloat(tree.Load(parent * 8));
            const float right = asfloat(tree.Load(parent * 8 + 4));
            tree.Store(parent * 4, asuint(left + right));
        }
        return;
    }
    if ((simulationFlags.w & emissionSchedulePass) != 0)
    {
        if (index == 0)
            scheduleEmission();
        return;
    }
    if ((simulationFlags.w & trailAgePass) != 0)
    {
        ageTrailsAndBuildFreeList(index);
        return;
    }
    if (index >= simulationHeader.x)
        return;
    const bool hasTrails = simulationFlags.y != 0;
    GpuParticleState particle = simulationParticles[index];
    if (simulationHeader.y != 0)
    {
        particle.positionAge.w = -1.0f;
        particle.randomData.y = 0;
    }
    const bool hasAttachedTrail = hasTrails && particle.randomData.y != 0;
    const uint trailBase = hasAttachedTrail ? (particle.randomData.y - 1) * trailStride : 0;
    const uint spawnCursor = simulationScheduler.Load(4);
    const uint spawnCount = simulationScheduler.Load(8);
    const uint spawnOffset = (index + simulationHeader.x - spawnCursor)
        % simulationHeader.x;
    if (spawnOffset < spawnCount)
    {
        if (hasAttachedTrail)
        {
            GpuTrailHeader trail = simulationTrails.Load<GpuTrailHeader>(trailBase);
            GpuTrailPoint oldTip = simulationTrails.Load<GpuTrailPoint>(
                trailPointAddress(trailBase, trailPointCapacity));
            oldTip.positionAge.w += simulationTiming.y;
            if (oldTip.positionAge.w < trail.lifetime)
                updateTrail(trailBase, trail, oldTip, true);
            else
                trail.attached = 0;
            simulationTrails.Store<GpuTrailHeader>(trailBase, trail);
        }
        uint randomState = asuint(simulationTiming.x) ^ (index * 0x9e3779b9u);
        const float3 sphereDirection = randomDirection(randomState);
        float3 position = 0.0f;
        if (simulationShape == 0)
            position = sphereDirection * simulationSpeedShape.z * pow(randomUnit(randomState), 1.0f / 3.0f);
        else if (simulationShape == 1)
            position = (float3(randomUnit(randomState), randomUnit(randomState), randomUnit(randomState))
                * 2.0f - 1.0f) * simulationBoxExtents;
        else if (simulationShape == 3)
        {
            const float fraction = pow(randomUnit(randomState), 1.0f / 3.0f);
            const float angle = randomUnit(randomState) * 6.28318530718f;
            const float radius = simulationSpeedShape.z * fraction * sqrt(randomUnit(randomState));
            position = float3(cos(angle) * radius, simulationBoxExtents.y * fraction, sin(angle) * radius);
        }
        else if (simulationShape >= 4 && simulationShape <= 7)
        {
            ByteAddressBuffer geometry = ResourceDescriptorHeap[emissionMesh.x];
            if (simulationShape == 5 || simulationShape == 7)
            {
                const uint vertex = min((uint)(randomUnit(randomState) * emissionMesh.z), emissionMesh.z - 1);
                position = emissionVertex(geometry, vertex);
            }
            else
            {
                RWByteAddressBuffer tree = ResourceDescriptorHeap[emissionMesh.y];
                const float total = asfloat(tree.Load(4));
                if (!isfinite(total) || total <= 0.0f)
                {
                    particle.positionAge.w = -1.0f;
                    particle.randomData.y = 0;
                    simulationParticles[index] = particle;
                    return;
                }
                float selection = min(randomUnit(randomState) * total, asfloat(asuint(total) - 1));
                uint node = 1;
                while (node < emissionMeshLayout.z)
                {
                    const float left = asfloat(tree.Load(node * 8));
                    if (selection < left)
                        node *= 2;
                    else
                    {
                        selection -= left;
                        node = node * 2 + 1;
                        const float right = asfloat(tree.Load(node * 4));
                        selection = min(selection, asfloat(asuint(right) - 1));
                    }
                }
                const uint3 indices = emissionTriangle(geometry, node - emissionMeshLayout.z);
                const float3 a = emissionVertex(geometry, indices.x);
                const float3 b = emissionVertex(geometry, indices.y);
                const float3 c = emissionVertex(geometry, indices.z);
                const float u = sqrt(randomUnit(randomState));
                const float v = randomUnit(randomState);
                position = a * (1.0f - u) + b * (u * (1.0f - v)) + c * (u * v);
            }
            if (!all(isfinite(position))
                || !all(isfinite(mul(float4(position, 1.0f), trailWorld).xyz)))
            {
                RWByteAddressBuffer tree = ResourceDescriptorHeap[emissionMesh.y];
                uint previous;
                tree.InterlockedOr(0, 1, previous);
                particle.positionAge.w = -1.0f;
                particle.randomData.y = 0;
                simulationParticles[index] = particle;
                return;
            }
        }
        else
        {
            const float angle = randomUnit(randomState) * 6.28318530718f;
            const float radius = simulationSpeedShape.z * sqrt(randomUnit(randomState));
            position = float3(cos(angle) * radius, 0.0f, sin(angle) * radius);
        }

        const float3 axis = normalize(simulationDirection.xyz);
        const float coneCosine = cos(simulationSpeedShape.w);
        const float coneZ = 1.0f - randomUnit(randomState) * (1.0f - coneCosine);
        const float coneAzimuth = randomUnit(randomState) * 6.28318530718f;
        const float coneRadial = sqrt(max(0.0f, 1.0f - coneZ * coneZ));
        const float3 helper = abs(axis.y) < 0.999f ? float3(0, 1, 0) : float3(1, 0, 0);
        const float3 tangent = normalize(cross(axis, helper));
        const float3 bitangent = cross(axis, tangent);
        float3 velocityDirection = normalize(axis * coneZ
            + tangent * (coneRadial * cos(coneAzimuth))
            + bitangent * (coneRadial * sin(coneAzimuth)));

        if ((simulationFlags.w & worldSimulation) != 0)
        {
            position = mul(float4(position, 1.0f), trailWorld).xyz;
            velocityDirection = mul(float4(velocityDirection, 0.0f), trailWorld).xyz;
            const float directionLengthSquared = dot(velocityDirection, velocityDirection);
            if (!isfinite(directionLengthSquared) || directionLengthSquared < 1e-8f
                || !all(isfinite(position)))
            {
                particle.positionAge.w = -1.0f;
                particle.randomData.y = 0;
                simulationParticles[index] = particle;
                return;
            }
            velocityDirection *= rsqrt(directionLengthSquared);
        }
        if (motionDistance > 0.0f)
        {
            const uint2 distanceBirths = simulationScheduler.Load2(28);
            if (spawnOffset >= distanceBirths.x)
            {
                const float along = asfloat(distanceBirths.y) + (spawnOffset - distanceBirths.x) * distanceSpacing;
                position += motionStartOffset + motionDelta * saturate(along / motionDistance);
            }
        }
        particle.positionAge = float4(position, 0.0f);
        particle.velocityLifetime = float4(velocityDirection
            * lerp(simulationSpeedShape.x, simulationSpeedShape.y, randomUnit(randomState))
            + emitterVelocity * velocityInheritance,
            lerp(simulationTiming.z, simulationTiming.w, randomUnit(randomState)));
        particle.startColor = simulationStartColor;
        if (simulationFlags.x != 0)
        {
            particle.startColor = lerp(simulationInitialColorMin, simulationInitialColorMax,
                float4(randomUnit(randomState), randomUnit(randomState),
                    randomUnit(randomState), randomUnit(randomState)));
        }
        particle.endColor = simulationEndColor;
        const float randomSize = simulationFlags.x != 0
            ? lerp(simulationSizeRange.z, simulationSizeRange.w, randomUnit(randomState))
            : simulationSizeRange.x;
        particle.sizeRotation = float4(randomSize, simulationSizeRange.y,
            lerp(simulationRotation.x, simulationRotation.y, randomUnit(randomState)),
            lerp(simulationRotation.z, simulationRotation.w, randomUnit(randomState)));
        const uint flipbookRandom = hashRandom(randomState);
        const uint selectedSet = curveBirth.x != 0
            ? min((uint)(randomUnit(randomState) * curveBirth.y), curveBirth.y - 1) : 0;
        particle.randomData = uint4(flipbookRandom, 0, curveBirth.x, selectedSet);
        particle.evaluatedSize.w = birthSizeScale.x;
        particle.evaluatedVelocity.w = birthSizeScale.y;
        evaluateParticleAppearance(particle, loadLifetimeCurveSet(particle.randomData.zw));
        if (hasTrails && simulationFlags.z != 0)
        {
            particle.randomData.y = allocateTrail(simulationHeader.x);
            if (particle.randomData.y != 0)
            {
                const uint base = (particle.randomData.y - 1) * trailStride;
                GpuTrailHeader trail = (GpuTrailHeader)0;
                trail.blend = (uint)trailSettings.w;
                trail.lifetime = trailSettings.x;
                trail.width = trailSettings.y;
                trail.minDistance = trailSettings.z;
                trail.padding = trailStyle.x;
                updateTrail(base, trail, particleTrailPoint(particle), false);
                simulationTrails.Store<GpuTrailHeader>(base, trail);
            }
        }
        simulationParticles[index] = particle;
        return;
    }

    if (simulationHeader.y != 0)
    {
        simulationParticles[index] = particle;
        return;
    }

    if (particle.positionAge.w >= 0.0f)
    {
        const float timeUntilDeath = max(0.0f, particle.velocityLifetime.w - particle.positionAge.w);
        const float endAge = particle.positionAge.w + simulationTiming.y;
        const bool expired = endAge >= particle.velocityLifetime.w;
        const float step = expired ? min(timeUntilDeath, simulationTiming.y) : simulationTiming.y;
        if (!expired || hasAttachedTrail)
        {
            const LifetimeCurveSet curves = loadLifetimeCurveSet(particle.randomData.zw);
            integrateParticle(particle, curves, step);
            particle.positionAge.w = expired ? particle.velocityLifetime.w : endAge;
            evaluateParticleAppearance(particle, curves);
        }
        if (hasAttachedTrail && simulationTiming.y > 0.0f)
        {
            GpuTrailHeader trail = simulationTrails.Load<GpuTrailHeader>(trailBase);
            GpuTrailPoint tip = particleTrailPoint(particle);
            tip.positionAge.w = simulationTiming.y - step;
            if (tip.positionAge.w < trail.lifetime && all(isfinite(tip.positionAge)))
                updateTrail(trailBase, trail, tip, expired);
            else if (expired)
                trail.attached = 0;
            simulationTrails.Store<GpuTrailHeader>(trailBase, trail);
        }
        if (expired)
        {
            particle.positionAge.w = -1.0f;
            particle.randomData.y = 0;
        }
        simulationParticles[index] = particle;
    }
}

StructuredBuffer<GpuParticleState> gpuParticles : register(t6);

cbuffer GpuParticleCompaction : register(b8)
{
    uint compactParticleLimit;
};

// D3D12_DRAW_ARGUMENTS followed by compacted particle slot indices.
RWByteAddressBuffer compactOutput : register(u1);
ByteAddressBuffer compactDrawData : register(t8);
static const uint drawArgumentBytes = 16;
groupshared uint compactPrefix[128];

[numthreads(128, 1, 1)]
void csCompact(uint lane : SV_GroupIndex)
{
    // One group per emitter. Contiguous chunks preserve the original slot order.
    const uint chunkSize = (compactParticleLimit + 127u) / 128u;
    const uint begin = lane * chunkSize;
    const uint end = min(begin + chunkSize, compactParticleLimit);
    uint2 aliveMask = 0u;
    for (uint slot = begin; slot < end; ++slot)
    {
        const GpuParticleState particle = gpuParticles[slot];
        if (particle.positionAge.w >= 0.0f && particle.velocityLifetime.w > 0.0f)
            aliveMask[(slot - begin) / 32u] |= 1u << ((slot - begin) % 32u);
    }

    const uint alive = countbits(aliveMask.x) + countbits(aliveMask.y);
    compactPrefix[lane] = alive;
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint stride = 1u; stride < 128u; stride <<= 1)
    {
        const uint previous = lane >= stride ? compactPrefix[lane - stride] : 0u;
        GroupMemoryBarrierWithGroupSync();
        compactPrefix[lane] += previous;
        GroupMemoryBarrierWithGroupSync();
    }

    uint destination = compactPrefix[lane] - alive;
    for (uint word = 0; word < 2; ++word)
    {
        uint mask = aliveMask[word];
        while (mask != 0u)
        {
            const uint slot = begin + word * 32u + (uint)firstbitlow(mask);
            compactOutput.Store(drawArgumentBytes + destination * 4u, slot);
            ++destination;
            mask &= mask - 1u;
        }
    }
    if (lane == 127u)
        compactOutput.Store4(0u, uint4(6u, compactPrefix[lane], 0u, 0u));
}

struct QuadInstance
{
    float3 origin;
    uint geometryKind;
    float3 rightOrEnd;
    float frameBlend;
    float3 upOrStartSide;
    float3 endSide;
    float2 uvOffset;
    float4 color;
    float4 endColor;
    float4 uvBounds;
    float4 nextUvBounds;
    float4 bandRange;
    float2 bandScroll;
    uint widthOffset, widthCount, colorOffset, colorCount;
    uint2 padding;
};

StructuredBuffer<QuadInstance> quadInstances : register(t7);
struct TrailCurveKey { float4 value; float position; float3 padding; };
StructuredBuffer<TrailCurveKey> trailCurveKeys : register(t18);

float4 sampleTrailCurve(uint offset, uint count, float position, float4 fallback)
{
    if (count == 0)
        return fallback;
    TrailCurveKey first = trailCurveKeys[offset];
    if (count == 1 || position <= first.position)
        return first.value;
    TrailCurveKey last = trailCurveKeys[offset + count - 1];
    if (position >= last.position)
        return last.value;
    uint lo = 0, hi = count - 1;
    while (hi - lo > 1)
    {
        const uint mid = lo + (hi - lo) / 2;
        if (position < trailCurveKeys[offset + mid].position)
            hi = mid;
        else
            lo = mid;
    }
    const TrailCurveKey a = trailCurveKeys[offset + lo];
    const TrailCurveKey b = trailCurveKeys[offset + hi];
    return lerp(a.value, b.value, saturate((position - a.position) / (b.position - a.position)));
}

struct PixelInput
{
    float4 position : SV_POSITION;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
    float4 uvBounds : TEXCOORD1;
    float2 uvOffset : TEXCOORD2;
    float4 nextUvBounds : TEXCOORD3;
    float frameBlend : TEXCOORD4;
    nointerpolation uint2 ribbonColorCurve : TEXCOORD5;
};

struct MeshVertexInput
{
    float3 position : POSITION;
    float2 uv : TEXCOORD0;
    float3 instancePosition : INSTANCE_POSITION;
    float3 instanceRight : INSTANCE_RIGHT;
    float3 instanceUp : INSTANCE_UP;
    float3 instanceNormal : INSTANCE_NORMAL;
    float4 color : COLOR;
    float4 uvBounds : TEXCOORD1;
    float2 uvOffset : TEXCOORD2;
    float4 nextUvBounds : TEXCOORD3;
    float frameBlend : TEXCOORD4;
};

PixelInput expandQuad(uint vertexId, QuadInstance instance)
{
    static const uint ribbonBand = 2;
    static const uint cornerIndices[6] = { 0, 1, 2, 2, 1, 3 };
    const uint corner = cornerIndices[vertexId];
    const bool positiveSide = (corner & 1u) != 0;
    const bool upperOrEnd = corner >= 2u;
    const float sideSign = positiveSide ? 1.0f : -1.0f;
    PixelInput output;
    float3 position;
    if (instance.geometryKind != 0)
    {
        float3 center = upperOrEnd ? instance.rightOrEnd : instance.origin;
        float3 side = upperOrEnd ? instance.endSide : instance.upOrStartSide;
        if (instance.geometryKind == ribbonBand)
        {
            const float t = upperOrEnd ? instance.bandRange.y : instance.bandRange.x;
            const float position = upperOrEnd ? instance.bandRange.w : instance.bandRange.z;
            const float3 startPerpendicular = cross(instance.rightOrEnd - instance.upOrStartSide, instance.uvBounds.xyz);
            const float3 endPerpendicular = cross(instance.endSide - instance.origin, instance.uvBounds.xyz);
            const float startLength = dot(startPerpendicular, startPerpendicular);
            const float endLength = dot(endPerpendicular, endPerpendicular);
            const float3 startSide = (startLength < 1e-10f ? instance.nextUvBounds.xyz
                : startPerpendicular * rsqrt(startLength)) * (0.5f * instance.uvOffset.x);
            const float3 endSide = (endLength < 1e-10f ? instance.nextUvBounds.xyz
                : endPerpendicular * rsqrt(endLength)) * (0.5f * instance.uvOffset.y);
            center = lerp(instance.origin, instance.rightOrEnd, t);
            side = lerp(startSide, endSide, t)
                * sampleTrailCurve(instance.widthOffset, instance.widthCount, position, 1.0f).x;
        }
        position = center + side * sideSign;
        const float t = instance.geometryKind == ribbonBand
            ? (upperOrEnd ? instance.bandRange.y : instance.bandRange.x) : (upperOrEnd ? 1.0f : 0.0f);
        output.color = lerp(instance.color, instance.endColor, t);
        output.uv = float2(positiveSide ? 1.0f : 0.0f,
            instance.geometryKind == ribbonBand ? (upperOrEnd ? instance.bandRange.w : instance.bandRange.z) : t);
    }
    else
    {
        float3 right = instance.rightOrEnd;
        float3 up = instance.upOrStartSide;
        position = instance.origin + right * sideSign
            + up * (upperOrEnd ? 1.0f : -1.0f);
        output.color = instance.color;
        output.uv = float2(positiveSide ? instance.uvBounds.z : instance.uvBounds.x,
            upperOrEnd ? instance.uvBounds.y : instance.uvBounds.w);
    }
    output.position = all(isfinite(position))
        ? mul(float4(position, 1.0f), viewProjection) : float4(2.0f, 2.0f, 2.0f, 1.0f);
    output.uvBounds = instance.geometryKind == ribbonBand ? float4(0, 0, 1, 1) : instance.uvBounds;
    output.uvOffset = instance.geometryKind == ribbonBand ? instance.bandScroll : instance.uvOffset;
    output.nextUvBounds = instance.geometryKind == ribbonBand ? float4(0, 0, 1, 1) : instance.nextUvBounds;
    output.frameBlend = instance.frameBlend;
    output.ribbonColorCurve = instance.geometryKind == ribbonBand
        ? uint2(instance.colorOffset, instance.colorCount) : uint2(0, 0);
    return output;
}

PixelInput vsMain(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
    return expandQuad(vertexId, quadInstances[instanceId]);
}

PixelInput transformParticleMesh(MeshVertexInput input)
{
    PixelInput output;
    const float3 position = input.instancePosition
        + input.instanceRight * input.position.x
        + input.instanceUp * input.position.y
        + input.instanceNormal * input.position.z;
    output.position = mul(float4(position, 1.0f), viewProjection);
    output.color = input.color;
    output.uv = lerp(input.uvBounds.xy, input.uvBounds.zw, saturate(input.uv));
    output.uvBounds = input.uvBounds;
    output.uvOffset = input.uvOffset;
    output.nextUvBounds = input.nextUvBounds;
    output.frameBlend = input.frameBlend;
    output.ribbonColorCurve = 0;
    return output;
}

float4 shadeParticle(PixelInput input, uint packedAppearance, float softness, float distortionStrength,
    float refractionStrength, uint primaryDescriptorIndex, uint secondaryDescriptorIndex,
    uint maskDescriptorIndex, uint distortionDescriptorIndex)
{
    SamplerState particleSampler = SamplerDescriptorHeap[particleSamplerDescriptorIndex];
    Texture2D primary = ResourceDescriptorHeap[NonUniformResourceIndex(primaryDescriptorIndex)];
    Texture2D secondary = ResourceDescriptorHeap[NonUniformResourceIndex(secondaryDescriptorIndex)];
    Texture2D mask = ResourceDescriptorHeap[NonUniformResourceIndex(maskDescriptorIndex)];
    Texture2D distortionMap = ResourceDescriptorHeap[NonUniformResourceIndex(distortionDescriptorIndex)];
    Texture2D sceneColor = ResourceDescriptorHeap[NonUniformResourceIndex(sceneColorDescriptorIndex)];
    Texture2D<float> sceneDepth = ResourceDescriptorHeap[NonUniformResourceIndex(sceneDepthDescriptorIndex)];
    const uint kind = packedAppearance & 255;
    const uint textureFlags = packedAppearance >> 16;
    const float2 extent = input.uvBounds.zw - input.uvBounds.xy;
    float2 localUv = float2(
        extent.x > 0.0f ? (input.uv.x - input.uvBounds.x) / extent.x : 0.5f,
        extent.y > 0.0f ? (input.uv.y - input.uvBounds.y) / extent.y : 0.5f);
    float2 offset = input.uvOffset;
    float2 distortion = localUv * 2.0f - 1.0f;
    if ((textureFlags & 4) != 0)
        distortion = distortionMap.Sample(particleSampler, frac(localUv + offset)).rg * 2.0f - 1.0f;
    if ((textureFlags & 4) != 0 && distortionStrength != 0.0f)
        offset += distortion * distortionStrength;
    if (any(offset != 0.0f))
        localUv = frac(localUv + offset);
    else
        localUv = saturate(localUv);
    float4 color = input.color;
    if (kind == 1)
    {
        const float2 uv = input.uvBounds.xy + localUv * extent;
        const float2 nextExtent = input.nextUvBounds.zw - input.nextUvBounds.xy;
        const float2 nextUv = input.nextUvBounds.xy + localUv * nextExtent;
        color *= lerp(primary.Sample(particleSampler, uv),
            primary.Sample(particleSampler, nextUv), input.frameBlend);
    }
    else if (kind == 0)
    {
        const float2 centeredUv = input.uv * 2.0f - 1.0f;
        color.a *= 1.0f - smoothstep(0.35f, 1.0f, length(centeredUv));
    }
    if ((textureFlags & 1) != 0)
        color *= secondary.Sample(particleSampler, localUv);
    if ((textureFlags & 2) != 0)
        color.a *= mask.Sample(particleSampler, localUv).r;
    if (refractionStrength != 0.0f)
    {
        uint width, height;
        sceneColor.GetDimensions(width, height);
        const float2 pixel = clamp(input.position.xy + distortion * refractionStrength,
            depthViewport.xy + 0.5f, depthViewport.xy + depthViewport.zw - 0.5f);
        color.rgb *= sceneColor.Sample(particleSampler, pixel / float2(width, height)).rgb;
    }
    if (softness > 0.0f)
    {
        const float2 ndc = float2(
            (input.position.x - depthViewport.x) / depthViewport.z * 2.0f - 1.0f,
            1.0f - (input.position.y - depthViewport.y) / depthViewport.w * 2.0f);
        const float sceneZ = sceneDepth.Load(int3(int2(input.position.xy), 0));
        const float zScale = depthRange.y - depthRange.x;
        const float4 sceneH = mul(float4(ndc, (sceneZ - depthRange.x) / zScale, 1.0f), inverseViewProjection);
        const float4 particleH = mul(float4(ndc, (input.position.z - depthRange.x) / zScale, 1.0f), inverseViewProjection);
        if (abs(sceneH.w) > 1e-8f && abs(particleH.w) > 1e-8f)
        {
            const float distance = dot(sceneH.xyz / sceneH.w - particleH.xyz / particleH.w, cameraForward.xyz);
            color.a *= saturate(distance / softness);
        }
    }
    return color;
}

float4 psMain(PixelInput input) : SV_TARGET
{
    input.color *= sampleTrailCurve(input.ribbonColorCurve.x, input.ribbonColorCurve.y, input.uv.y, 1.0f);
    float4 color = shadeParticle(input, appearance, softDistance, uvDistortion, refractionPixels,
        particleTextureDescriptorIndex, secondaryTextureDescriptorIndex, maskTextureDescriptorIndex,
        distortionTextureDescriptorIndex);
    const uint blendMode = (appearance >> 8) & 255;
    if (blendMode == 2 || blendMode == 4)
        color.rgb *= color.a;
    else if (blendMode == 3)
        color.rgb = lerp(1.0f, color.rgb, color.a);
    return color;
}

// Indirect layout: particle SRV, four root constants, mesh SRV, DRAW arguments, sort metadata.
struct ParticleCommand
{
    uint2 geometry;
    uint4 selection;
    uint2 meshGeometry;
    uint4 draw;
    float depth;
    uint ordinal;
};

struct ParticleMaterial
{
    uint4 textures;
    uint appearance;
    float softness;
    float distortion;
    float refraction;
};

struct ParticleEmitterDraw
{
    row_major float4x4 world;
    float4 sizeScale;
    float4 orientation;
    float4 scrollTiming;
    float4 atlasInset;
    uint4 flipbook;
    uint4 sequence;
    uint4 mesh; // GPU vertex address, vertex count
};

struct ParticleMeshVertex { float3 position; float2 uv; };
struct ParticleFrame { uint cell; float duration; };

cbuffer ParticleSelection : register(b9) { uint4 particleSelection; };
cbuffer ParticleCamera : register(b10)
{
    float4 particleRight;
    float4 particleUp;
    float4 particleForward;
    float4 particleEye;
};
cbuffer ParticleTarget : register(b12) { uint particleTargetUnorm; };
ByteAddressBuffer particleGeometry : register(t9);
StructuredBuffer<ParticleMaterial> particleMaterials : register(t11);
StructuredBuffer<ParticleEmitterDraw> particleEmitters : register(t12);
StructuredBuffer<ParticleFrame> particleFrames : register(t13);
struct TrailStyle
{
    float2 uvOffset;
    uint widthOffset, widthCount, colorOffset, colorCount;
    uint2 padding;
};
StructuredBuffer<TrailStyle> trailStyles : register(t17);
ByteAddressBuffer sortTrails : register(t14);
ByteAddressBuffer particleMeshGeometry : register(t16);
cbuffer ParticleSortConstants : register(b11)
{
    uint4 sortParameters; // mode, count, offset/stride, material/span
    uint4 sortGeometry;   // GPU address in xy, emitter or trail-style base in z, dispatch base in w
};
RWStructuredBuffer<ParticleCommand> particleCommands : register(u2);
RWByteAddressBuffer particleCommandCount : register(u3);

struct TrailSegment
{
    GpuTrailPoint previous, start, end, next;
    float width, lifetime;
    uint blend, style;
};

GpuTrailPoint readTrailPoint(ByteAddressBuffer geometry, uint base, GpuTrailHeader header, uint index,
    uint tipIndex = 0xffffffffu)
{
    const uint slot = index == tipIndex ? trailPointCapacity : (header.first + index) % trailPointCapacity;
    return geometry.Load<GpuTrailPoint>(trailPointAddress(base, slot));
}

bool readTrailSegment(ByteAddressBuffer geometry, uint index, out TrailSegment segment)
{
    segment = (TrailSegment)0;
    const uint base = (index / trailPointCapacity) * trailStride;
    const uint offset = index % trailPointCapacity;
    const GpuTrailHeader header = geometry.Load<GpuTrailHeader>(base);
    uint count = header.count;
    if (count == 0 || offset + 1 > count)
        return false;
    uint tipIndex = 0xffffffffu;
    if (header.attached != 0)
    {
        const GpuTrailPoint tip = geometry.Load<GpuTrailPoint>(trailPointAddress(base, trailPointCapacity));
        const GpuTrailPoint last = readTrailPoint(geometry, base, header, count - 1);
        const float3 movement = tip.positionAge.xyz - last.positionAge.xyz;
        if (dot(movement, movement) <= 1e-10f)
            tipIndex = count - 1;
        else
            tipIndex = count++;
    }
    if (offset + 1 >= count)
        return false;
    segment.start = readTrailPoint(geometry, base, header, offset, tipIndex);
    segment.end = readTrailPoint(geometry, base, header, offset + 1, tipIndex);
    const uint previous = offset == 0 ? 0 : offset - 1;
    const uint next = min(offset + 2, count - 1);
    segment.previous = readTrailPoint(geometry, base, header, previous, tipIndex);
    segment.next = readTrailPoint(geometry, base, header, next, tipIndex);
    segment.width = header.width;
    segment.lifetime = header.lifetime;
    segment.blend = header.blend;
    segment.style = header.padding;
    const float3 delta = segment.end.positionAge.xyz - segment.start.positionAge.xyz;
    return dot(delta, delta) > 1e-10f && all(isfinite(delta))
        && (segment.start.color.a > 0.0f || segment.end.color.a > 0.0f);
}

bool fartherFirst(ParticleCommand a, ParticleCommand b)
{
    if ((a.draw.y != 0) != (b.draw.y != 0))
        return a.draw.y != 0;
    return a.depth == b.depth ? a.ordinal < b.ordinal : a.depth > b.depth;
}

[numthreads(128, 1, 1)]
void csSortParticles(uint index : SV_DispatchThreadID)
{
    index += sortGeometry.w;
    if (index >= sortParameters.y)
        return;
    if (sortParameters.x == 0)
    {
        const uint destination = index + sortParameters.z;
        ParticleCommand command = (ParticleCommand)0;
        command.ordinal = destination;
        if (index < compactDrawData.Load(4))
        {
            const uint slot = compactDrawData.Load(drawArgumentBytes + index * 4);
            const GpuParticleState particle = gpuParticles[slot];
            const float3 center = mul(float4(particle.positionAge.xyz, 1.0f),
                particleEmitters[sortGeometry.z].world).xyz;
            command.depth = dot(center - particleEye.xyz, particleForward.xyz);
            if (isfinite(command.depth))
            {
                const uint4 mesh = particleEmitters[sortGeometry.z].mesh;
                command.geometry = sortGeometry.xy;
                command.meshGeometry = mesh.z != 0 ? mesh.xy : sortGeometry.xy;
                command.selection = uint4(slot, mesh.z != 0 ? 4u : 2u, sortParameters.w, sortGeometry.z);
                command.draw = uint4(mesh.z != 0 ? mesh.z : 6u, 1u, 0u, 0u);
            }
        }
        particleCommands[destination] = command;
    }
    else if (sortParameters.x == 1)
    {
        const uint partner = index ^ sortParameters.z;
        if (partner <= index)
            return;
        const ParticleCommand a = particleCommands[index];
        const ParticleCommand b = particleCommands[partner];
        const bool descending = (index & sortParameters.w) == 0;
        if (descending ? fartherFirst(b, a) : fartherFirst(a, b))
        {
            particleCommands[index] = b;
            particleCommands[partner] = a;
        }
    }
    else if (sortParameters.x == 2)
    {
        if (index != 0)
            return;
        uint lo = 0, hi = sortParameters.y;
        while (lo < hi)
        {
            const uint mid = lo + (hi - lo) / 2u;
            if (particleCommands[mid].draw.y != 0)
                lo = mid + 1u;
            else
                hi = mid;
        }
        particleCommandCount.Store(0, lo);
    }
    else if (sortParameters.x == 4)
    {
        ParticleCommand command = (ParticleCommand)0;
        const uint destination = index + sortParameters.z;
        command.ordinal = destination;
        TrailSegment segment;
        if (readTrailSegment(sortTrails, index, segment))
        {
            const float3 center = segment.start.positionAge.xyz * 0.5f + segment.end.positionAge.xyz * 0.5f;
            command.depth = dot(center - particleEye.xyz, particleForward.xyz);
            if (isfinite(command.depth))
            {
                command.geometry = sortGeometry.xy;
                command.meshGeometry = sortGeometry.xy;
                const uint style = sortGeometry.z + segment.style;
                command.selection = uint4(index, 3u, sortParameters.w + segment.style * 5u + segment.blend, style);
                command.draw = uint4(6u * (trailStyles[style].widthCount + 1u), 1u, 0u, 0u);
            }
        }
        particleCommands[destination] = command;
    }
    else
        particleCommands[index + sortParameters.z] = (ParticleCommand)0;
}

float3 directionOr(float3 value, float3 fallback)
{
    const float squared = dot(value, value);
    return squared < 1e-8f || !isfinite(squared) ? fallback : value * rsqrt(squared);
}

float3 trailSide(float3 tangent)
{
    const float scale = max(abs(tangent.x), max(abs(tangent.y), abs(tangent.z)));
    if (scale < 1e-10f || !isfinite(scale))
        return particleRight.xyz;
    const float3 side = cross(tangent / scale, particleForward.xyz);
    const float lengthSquared = dot(side, side);
    return lengthSquared < 1e-10f ? particleRight.xyz : side * rsqrt(lengthSquared);
}

float2 trailSegmentPositions(ByteAddressBuffer geometry, uint index)
{
    const uint base = (index / trailPointCapacity) * trailStride;
    const uint offset = index % trailPointCapacity;
    const GpuTrailHeader header = geometry.Load<GpuTrailHeader>(base);
    uint count = header.count;
    uint tipIndex = 0xffffffffu;
    if (header.attached != 0)
    {
        const GpuTrailPoint tip = geometry.Load<GpuTrailPoint>(trailPointAddress(base, trailPointCapacity));
        const GpuTrailPoint last = readTrailPoint(geometry, base, header, count - 1);
        const float3 movement = tip.positionAge.xyz - last.positionAge.xyz;
        tipIndex = dot(movement, movement) <= 1e-10f ? count - 1 : count++;
    }
    float total = 0.0f;
    float start = 0.0f;
    float end = 0.0f;
    GpuTrailPoint previous = readTrailPoint(geometry, base, header, 0, tipIndex);
    for (uint i = 1; i < count; ++i)
    {
        const GpuTrailPoint current = readTrailPoint(geometry, base, header, i, tipIndex);
        const float distance = length(current.positionAge.xyz - previous.positionAge.xyz);
        total += distance;
        if (i == offset)
            start = total;
        if (i == offset + 1)
            end = total;
        previous = current;
    }
    return total > 1e-10f && isfinite(total) ? float2(start, end) / total : float2(0, 0);
}

float3 sampleParticleFlipbook(ParticleEmitterDraw emitter, float age, float normalizedAge, uint seed)
{
    const uint mode = emitter.flipbook.z;
    const uint loops = emitter.flipbook.w;
    const uint count = mode == 2 ? emitter.sequence.y : emitter.flipbook.x * emitter.flipbook.y;
    const uint start = emitter.sequence.z != 0 ? seed % count : 0;
    uint frame = 0;
    float blend = 0;
    bool hold = false;
    if (mode == 2)
    {
        const float duration = emitter.scrollTiming.w;
        const float cycle = floor(age / duration);
        hold = loops != 0 && cycle >= loops;
        float remaining = fmod(age, duration);
        frame = count - 1;
        if (!hold)
        {
            for (uint i = 0; i < count; ++i)
            {
                const float length = particleFrames[emitter.sequence.x + (start + i) % count].duration;
                if (remaining < length || i + 1 == count)
                {
                    frame = i;
                    blend = saturate(remaining / length);
                    break;
                }
                remaining -= length;
            }
            hold = loops != 0 && cycle >= loops - 1 && frame + 1 == count;
        }
    }
    else
    {
        const float phase = mode == 0 ? normalizedAge * count : age * emitter.scrollTiming.z;
        const float cycle = floor(phase / count);
        const bool finished = mode == 0 ? phase >= count : loops != 0 && cycle >= loops;
        frame = finished ? count - 1 : (uint)fmod(phase, count);
        hold = finished || (frame + 1 == count && (mode == 0 || (loops != 0 && cycle >= loops - 1)));
        blend = frac(phase);
    }
    const uint current = (start + frame) % count;
    const uint next = hold ? current : (current + 1) % count;
    return float3(mode == 2 ? particleFrames[emitter.sequence.x + current].cell : current,
        mode == 2 ? particleFrames[emitter.sequence.x + next].cell : next,
        hold || emitter.sequence.w == 0 ? 0.0f : blend);
}

float4 particleAtlasBounds(uint frame, uint2 grid, float2 inset)
{
    const float2 extent = rcp(float2(grid));
    const float2 origin = float2(frame % grid.x, frame / grid.x) * extent;
    return float4(origin + inset, origin + extent - inset);
}

PixelInput vsSorted(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    const uint index = particleSelection.x + instance;
    if (particleSelection.y == 0)
        return expandQuad(vertex, particleGeometry.Load<QuadInstance>(index * 176));
    if (particleSelection.y == 3)
    {
        TrailSegment segment;
        readTrailSegment(particleGeometry, index, segment);
        const TrailStyle style = trailStyles[particleSelection.w];
        const float2 segmentPositions = segment.style == 0 ? float2(0.0f, 1.0f)
            : trailSegmentPositions(particleGeometry, index);
        const uint section = vertex / 6u;
        float startPosition = segmentPositions.x;
        float endPosition = segmentPositions.y;
        if (style.widthCount != 0)
        {
            if (section != 0)
                startPosition = clamp(trailCurveKeys[style.widthOffset + section - 1].position,
                    segmentPositions.x, segmentPositions.y);
            if (section < style.widthCount)
                endPosition = clamp(trailCurveKeys[style.widthOffset + section].position,
                    segmentPositions.x, segmentPositions.y);
        }
        const float lengthRange = segmentPositions.y - segmentPositions.x;
        const float startT = lengthRange > 0.0f ? (startPosition - segmentPositions.x) / lengthRange : 0.0f;
        const float endT = lengthRange > 0.0f ? (endPosition - segmentPositions.x) / lengthRange : 0.0f;
        const float startFade = saturate(1.0f - segment.start.positionAge.w / segment.lifetime);
        const float endFade = saturate(1.0f - segment.end.positionAge.w / segment.lifetime);
        QuadInstance band = (QuadInstance)0;
        band.geometryKind = 1;
        band.origin = lerp(segment.start.positionAge.xyz, segment.end.positionAge.xyz, startT);
        band.rightOrEnd = lerp(segment.start.positionAge.xyz, segment.end.positionAge.xyz, endT);
        const float3 startSide = trailSide(segment.end.positionAge.xyz - segment.previous.positionAge.xyz)
            * (segment.width * startFade * 0.5f);
        const float3 endSide = trailSide(segment.next.positionAge.xyz - segment.start.positionAge.xyz)
            * (segment.width * endFade * 0.5f);
        band.upOrStartSide = lerp(startSide, endSide, startT)
            * sampleTrailCurve(style.widthOffset, style.widthCount, startPosition, 1.0f).x;
        band.endSide = lerp(startSide, endSide, endT)
            * sampleTrailCurve(style.widthOffset, style.widthCount, endPosition, 1.0f).x;
        const float4 startColor = float4(segment.start.color.rgb, segment.start.color.a * startFade);
        const float4 endColor = float4(segment.end.color.rgb, segment.end.color.a * endFade);
        band.color = lerp(startColor, endColor, startT);
        band.endColor = lerp(startColor, endColor, endT);
        band.uvBounds = band.nextUvBounds = float4(0, 0, 1, 1);
        band.uvOffset = style.uvOffset;
        PixelInput output = expandQuad(vertex % 6u, band);
        output.uv.y = output.uv.y == 0.0f ? startPosition : endPosition;
        return output;
    }
    const GpuParticleState particle = particleGeometry.Load<GpuParticleState>(index * gpuParticleStride);
    if (!all(particle.evaluatedSize.xyz > 0) || !all(isfinite(particle.evaluatedSize.xyz))
        || particle.evaluatedColor.a <= 0 || !all(isfinite(particle.evaluatedColor)))
        return (PixelInput)0;
    const ParticleEmitterDraw emitter = particleEmitters[particleSelection.w];
    const float age = saturate(particle.positionAge.w / particle.velocityLifetime.w);
    const float3 forward = particleForward.xyz;
    float3 right = particleRight.xyz;
    float3 up = particleUp.xyz;
    float stretch = 1.0f;
    const uint orientation = (uint)emitter.orientation.w;
    if (orientation == 1 || orientation == 5)
    {
        const float3 velocity = mul(float4(particle.evaluatedVelocity.xyz, 0.0f), emitter.world).xyz;
        const float3 projected = velocity - forward * dot(velocity, forward);
        if (dot(projected, projected) > 1e-8f)
        {
            up = normalize(projected);
            right = normalize(cross(up, forward));
        }
        if (orientation == 5)
            stretch += length(velocity) * emitter.sizeScale.w;
    }
    else if (orientation == 2)
    {
        up = normalize(emitter.orientation.xyz);
        right = directionOr(cross(up, forward), normalize(cross(up, right)));
    }
    else if (orientation == 3 || orientation == 4)
    {
        const float3 normal = orientation == 3 ? float3(0, 1, 0) : normalize(emitter.orientation.xyz);
        const float3 fallback = abs(normal.y) > 0.99f ? float3(0, 0, 1) : float3(0, 1, 0);
        right = directionOr(cross(fallback, normal), particleRight.xyz);
        up = normalize(cross(normal, right));
    }
    const float size = particle.evaluatedSize.x * emitter.sizeScale.z * 0.5f;
    float sine, cosine;
    sincos(particle.sizeRotation.z, sine, cosine);
    QuadInstance quad = (QuadInstance)0;
    quad.origin = mul(float4(particle.positionAge.xyz, 1.0f), emitter.world).xyz;
    quad.rightOrEnd = (right * cosine + up * sine) * size * particle.evaluatedSize.y;
    quad.upOrStartSide = (up * cosine - right * sine) * size * particle.evaluatedSize.z * stretch;
    quad.color = particle.evaluatedColor;
    quad.uvOffset = frac(particle.positionAge.w * emitter.scrollTiming.xy);
    if ((particleMaterials[particleSelection.z].appearance & 255) == 1)
    {
        const float3 frames = sampleParticleFlipbook(emitter, particle.positionAge.w, age, particle.randomData.x);
        const float2 inset = emitter.atlasInset.xy;
        quad.uvBounds = particleAtlasBounds((uint)frames.x, emitter.flipbook.xy, inset);
        quad.nextUvBounds = particleAtlasBounds((uint)frames.y, emitter.flipbook.xy, inset);
        quad.frameBlend = frames.z;
    }
    else
    {
        quad.uvBounds = float4(0, 0, 1, 1);
        quad.nextUvBounds = quad.uvBounds;
    }
    if (particleSelection.y == 4)
    {
        const ParticleMeshVertex meshVertex = particleMeshGeometry.Load<ParticleMeshVertex>(vertex * 20);
        MeshVertexInput input;
        input.position = meshVertex.position;
        input.uv = meshVertex.uv;
        input.instancePosition = quad.origin;
        input.instanceRight = quad.rightOrEnd * 2.0f;
        input.instanceUp = quad.upOrStartSide * 2.0f;
        input.instanceNormal = normalize(cross(right, up)) * (size * 2.0f);
        input.color = quad.color;
        input.uvBounds = quad.uvBounds;
        input.uvOffset = quad.uvOffset;
        input.nextUvBounds = quad.nextUvBounds;
        input.frameBlend = quad.frameBlend;
        return transformParticleMesh(input);
    }
    return expandQuad(vertex, quad);
}

struct ParticleBlendOutput { float4 source : SV_Target0; float4 destinationFactor : SV_Target1; };

ParticleBlendOutput psSorted(PixelInput input)
{
    const ParticleMaterial material = particleMaterials[particleSelection.z];
    if (particleSelection.y == 3)
    {
        const TrailStyle style = trailStyles[particleSelection.w];
        input.color *= sampleTrailCurve(style.colorOffset, style.colorCount, input.uv.y, 1.0f);
    }
    else if (particleSelection.y == 0)
        input.color *= sampleTrailCurve(input.ribbonColorCurve.x, input.ribbonColorCurve.y, input.uv.y, 1.0f);
    const float4 color = shadeParticle(input, material.appearance, material.softness, material.distortion,
        material.refraction, material.textures.x, material.textures.y, material.textures.z, material.textures.w);
    const uint mode = (material.appearance >> 8) & 255;
    const bool normalizedTarget = particleTargetUnorm != 0;
    const float alpha = normalizedTarget ? saturate(color.a) : color.a;
    const float3 weighted = (mode < 2 && normalizedTarget ? saturate(color.rgb) : color.rgb)
        * (mode < 2 ? alpha : color.a);
    ParticleBlendOutput output;
    output.source = float4(normalizedTarget ? saturate(weighted) : weighted, alpha);
    output.destinationFactor = float4((1.0f - alpha).xxx, 0.0f);
    if (mode == 1)
    {
        output.source.a = 0.0f;
        output.destinationFactor = 1.0f;
    }
    else if (mode == 3)
    {
        output.source = 0.0f;
        const float3 factor = lerp(1.0f, color.rgb, color.a);
        output.destinationFactor = float4(normalizedTarget ? saturate(factor) : factor, 1.0f);
    }
    else if (mode == 4)
    {
        output.source.a = 0.0f;
        output.destinationFactor = float4(1.0f - output.source.rgb, 1.0f);
    }
    return output;
}
