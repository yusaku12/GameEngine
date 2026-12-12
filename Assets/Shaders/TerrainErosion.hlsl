struct Sample
{
    float height;
    float y;
};

struct Cell
{
    float height;
    float water;
    float sediment;
    float eroded;
    float deposited;
    float exported;
    float lostWater;
    float padding;
};

struct Budget
{
    float4 sediment; // Eroded, deposited, exported, initial height.
    float4 water; // Final height, initial water, final water, lost water.
};

cbuffer Recipe : register(b0)
{
    uint width;
    uint height;
    uint droplets;
    uint seed;
    uint lifetime;
    uint radius;
    uint step;
    uint groupCount;
    float inertia;
    float capacity;
    float minimumSlope;
    float depositRate;
    float erosionRate;
    float evaporation;
    float gravity;
    float initialWater;
    float initialSpeed;
    float heightScale;
    float heightOffset;
    uint padding;
};

StructuredBuffer<Sample> source : register(t0);
StructuredBuffer<Cell> cells : register(t1);
StructuredBuffer<float4> fluxes : register(t2);
StructuredBuffer<Budget> groups : register(t3);
StructuredBuffer<uint> statusInput : register(t4);
RWStructuredBuffer<uint> rain : register(u0);
RWStructuredBuffer<Cell> outputCells : register(u1);
RWStructuredBuffer<float4> outputFluxes : register(u2);
RWStructuredBuffer<Sample> outputHeights : register(u3);
RWStructuredBuffer<Budget> outputGroups : register(u4);
RWStructuredBuffer<Budget> outputBudget : register(u5);
RWStructuredBuffer<uint> status : register(u6);
RWStructuredBuffer<uint> validation : register(u7);

static const float TIME_STEP = 0.125f;
static const int2 DIRECTIONS[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
static const uint OPPOSITE[4] = { 1, 0, 3, 2 };
groupshared float4 sedimentSums[256];
groupshared float4 waterSums[256];

uint hashValue(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352d;
    value ^= value >> 15;
    value *= 0x846ca68b;
    value ^= value >> 16;
    return value;
}

bool inside(int2 position)
{
    return all(position >= 0) && position.x < (int)width && position.y < (int)height;
}

uint indexOf(int2 position)
{
    return (uint)position.y * width + (uint)position.x;
}

float total(float4 value)
{
    return ((value.x + value.y) + value.z) + value.w;
}

[numthreads(64, 1, 1)]
void csClear(uint3 id : SV_DispatchThreadID)
{
    if (id.x < width * height)
        rain[id.x] = 0;
    if (id.x == 0)
        status[0] = 0;
}

[numthreads(64, 1, 1)]
void csRain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < droplets)
        InterlockedAdd(rain[hashValue(seed ^ hashValue(id.x + 0x9e3779b9)) % (width * height)], 1);
}

[numthreads(64, 1, 1)]
void csInit(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width * height)
        return;
    Cell cell = (Cell)0;
    cell.height = source[id.x].height;
    cell.water = (float)rain[id.x] * initialWater;
    if (!isfinite(cell.height) || cell.height < 0 || cell.height > 1)
        InterlockedOr(status[0], 8);
    outputCells[id.x] = cell;
    outputFluxes[id.x] = 0;
}

[numthreads(64, 1, 1)]
void csFlux(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width * height)
        return;
    const int2 position = int2(id.x % width, id.x / width);
    const Cell cell = cells[id.x];
    if (cell.water == 0)
    {
        outputFluxes[id.x] = 0;
        return;
    }
    float4 drop = 0;
    for (uint direction = 0; direction < 4; ++direction)
    {
        const int2 neighbor = position + DIRECTIONS[direction];
        const float head = inside(neighbor) ? cells[indexOf(neighbor)].height + cells[indexOf(neighbor)].water : cell.height;
        drop[direction] = max(0.0f, cell.height + cell.water - head);
    }
    float4 flux = inertia * fluxes[id.x] + (1.0f - inertia) * gravity * TIME_STEP * TIME_STEP * drop;
    if (step == 0 && total(drop) > 0)
        flux += initialSpeed * TIME_STEP * cell.water * (drop / total(drop));
    const float sum = total(flux);
    // Leave a rounding margin when limiting four independent outgoing volumes.
    if (sum > cell.water && sum > 0)
        flux *= (cell.water / sum) * (1.0f - 4.0f * 1.1920928955078125e-7f);
    outputFluxes[id.x] = flux;
}

float gradient(int2 position, int2 direction)
{
    const int2 low = clamp(position - direction * (int)radius, int2(0, 0), int2(width - 1, height - 1));
    const int2 high = clamp(position + direction * (int)radius, int2(0, 0), int2(width - 1, height - 1));
    return (cells[indexOf(high)].height - cells[indexOf(low)].height)
        / (float)max(abs(high.x - low.x) + abs(high.y - low.y), 1);
}

float depositedHeight(float current, float amount)
{
    float result = min(1.0f, current + amount);
    // Round down one ULP rather than discard an otherwise valid deposit.
    if (result - current > amount)
        result = asfloat(asuint(result) - 1u);
    return result;
}

[numthreads(64, 1, 1)]
void csExchange(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width * height)
        return;
    const int2 position = int2(id.x % width, id.x / width);
    Cell cell = cells[id.x];
    const float4 flux = fluxes[id.x];
    const float2 velocity = cell.water > 0 ? float2(flux.y - flux.x, flux.w - flux.z) / cell.water / TIME_STEP : 0;
    const float slope = length(float2(gradient(position, int2(1, 0)), gradient(position, int2(0, 1))));
    const float target = max(slope, minimumSlope) * length(velocity) * cell.water * capacity;
    if (cell.sediment > target)
    {
        const float amount = min(cell.sediment, (cell.sediment - target) * depositRate);
        const float nextHeight = depositedHeight(cell.height, amount);
        const float deposited = nextHeight - cell.height;
        cell.height = nextHeight;
        cell.sediment -= deposited;
        cell.deposited += deposited;
    }
    else
    {
        const float nextHeight = max(0.0f, cell.height - (target - cell.sediment) * erosionRate);
        const float removed = cell.height - nextHeight;
        cell.height = nextHeight;
        cell.sediment += removed;
        cell.eroded += removed;
    }
    outputCells[id.x] = cell;
}

[numthreads(64, 1, 1)]
void csTransport(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width * height)
        return;
    const int2 position = int2(id.x % width, id.x / width);
    Cell cell = cells[id.x];
    const float4 outgoing = fluxes[id.x];
    const float fraction = cell.water > 0 ? min(1.0f, total(outgoing) / cell.water) : 0;
    float water = cell.water * (1.0f - fraction);
    float sediment = cell.sediment * (1.0f - fraction);
    for (uint direction = 0; direction < 4; ++direction)
    {
        const int2 neighbor = position + DIRECTIONS[direction];
        if (inside(neighbor))
        {
            const uint index = indexOf(neighbor);
            const Cell donor = cells[index];
            const float incoming = fluxes[index][OPPOSITE[direction]];
            water += incoming;
            sediment += donor.water > 0 ? donor.sediment * min(1.0f, incoming / donor.water) : 0;
        }
        else
        {
            cell.exported += cell.water > 0 ? cell.sediment * min(1.0f, outgoing[direction] / cell.water) : 0;
            cell.lostWater += outgoing[direction];
        }
    }
    cell.water = water * (1.0f - evaporation);
    // Avoid overflowing reciprocal divisions when a drying volume becomes subnormal.
    if (cell.water > 0 && cell.water < 1.1754943508222875e-38f)
        cell.water = 0;
    cell.sediment = sediment;
    cell.lostWater += water - cell.water;
    outputCells[id.x] = cell;
}

[numthreads(256, 1, 1)]
void csFinish(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    float4 sediment = 0, water = 0;
    if (id.x < width * height)
    {
        const Cell cell = cells[id.x];
        const float finalHeight = depositedHeight(cell.height, cell.sediment);
        const float settled = finalHeight - cell.height;
        Sample result;
        result.height = finalHeight;
        precise float scaled = finalHeight * heightScale;
        precise float y = heightOffset + scaled;
        result.y = y;
        outputHeights[id.x] = result;
        sediment = float4(cell.eroded, cell.deposited + settled,
            cell.exported + cell.sediment - settled, source[id.x].height);
        water = float4(finalHeight, (float)rain[id.x] * initialWater, cell.water, cell.lostWater);
        if (!all(isfinite(sediment)) || !all(isfinite(water)) || !isfinite(result.y)
            || finalHeight < 0 || finalHeight > 1 || cell.water < 0 || cell.sediment < 0
            || any(sediment.xyz < 0) || any(water.yzw < 0))
            InterlockedOr(status[0], 8);
    }
    sedimentSums[thread] = sediment;
    waterSums[thread] = water;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride /= 2)
    {
        if (thread < stride)
        {
            sedimentSums[thread] += sedimentSums[thread + stride];
            waterSums[thread] += waterSums[thread + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (thread == 0)
    {
        Budget budget;
        budget.sediment = sedimentSums[0];
        budget.water = waterSums[0];
        outputGroups[group.x] = budget;
    }
}

[numthreads(1, 1, 1)]
void csReduce()
{
    Budget sum = (Budget)0;
    float4 sedimentCorrection = 0, waterCorrection = 0;
    for (uint index = 0; index < groupCount; ++index)
    {
        const Budget value = groups[index];
        precise float4 sediment = value.sediment - sedimentCorrection;
        precise float4 nextSediment = sum.sediment + sediment;
        sedimentCorrection = (nextSediment - sum.sediment) - sediment;
        sum.sediment = nextSediment;
        precise float4 water = value.water - waterCorrection;
        precise float4 nextWater = sum.water + water;
        waterCorrection = (nextWater - sum.water) - water;
        sum.water = nextWater;
    }
    outputBudget[0] = sum;
}

[numthreads(1, 1, 1)]
void csValidate()
{
    InterlockedOr(validation[0], statusInput[0]);
}
