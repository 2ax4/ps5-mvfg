// Host check for G6_LSFG_QUALITY=1 (patch_lsfg_quality.py): the patched loader reads the quality set out of the owner's
// Lossless.dll, every module translates, and the r8 -> r32f retype (the flow images on ps5vk) applies to them.
// Build/run against the staged /tmp/lsfg-src (tests/run_quality_ids_test.sh).
#include <cstdio>

#include "lossless_dll.h"
#include "lsfg_translate.h"

using lsfg::u32;
using lsfg::u64;

int main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "Lossless.dll";
	lsfg::ShaderModules modules;
	u64 size = 0;
	const lsfg::LosslessStatus status = lsfg::LoadShaderModules(path, modules, &size);
	std::printf("load: %s (%llu bytes), %zu modules\n", lsfg::LosslessStatusText(status), (unsigned long long)size,
		modules.size());
	if (status != lsfg::LosslessStatus::Ok)
		return 1;
	int bad = 0;
	auto need = [&](u32 id) {
		if (!modules.count(id))
		{
			std::printf("missing id %u\n", id);
			++bad;
		}
	};
	using namespace lsfg::QualityShader;
	need(MIPMAPS);
	need(GENERATE);
	for (u32 id : ALPHA) need(id);
	for (u32 id : BETA) need(id);
	for (u32 id : GAMMA) need(id);
	for (u32 id : DELTA) need(id);
	size_t retyped = 0;
	for (auto& [id, words] : modules)
	{
		std::vector<u32> copy = words;
		const size_t n = lsfg::RetypeStorageImages(copy, lsfg::SPIRV_IMAGE_FORMAT_R8, lsfg::SPIRV_IMAGE_FORMAT_R32F);
		retyped += n;
		std::printf("  id %u: %zu words, entry %s, %zu r8 storage retyped\n", id, words.size(),
			lsfg::DescribeSpirv(words).entry_point.c_str(), n);
	}
	std::printf("%s: %d missing, %zu r8 storage declarations retyped in all\n", bad ? "FAIL" : "OK", bad, retyped);
	return bad ? 1 : 0;
}
