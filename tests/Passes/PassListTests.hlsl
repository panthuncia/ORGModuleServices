// What one dispatch of PassListTests.cpp was given: both routes to its constants, its number and its handle entry.

cbuffer Push : register(b0)
{
	uint outputIndex;
	uint constantsIndex;
	uint latchIndex;
	uint latchOffset;
	uint stepNumber;
	uint handle;
};

struct Values
{
	uint first;
	uint second;
};

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	ConstantBuffer<Values> constants = ResourceDescriptorHeap[constantsIndex];
	ByteAddressBuffer latch = ResourceDescriptorHeap[latchIndex];
	RWTexture2D<uint4> output = ResourceDescriptorHeap[outputIndex];
	output[uint2(stepNumber, id.x)] = uint4(constants.first, latch.Load(latchOffset + 4), stepNumber, handle);
}
