#include "Utils/ShaderCacheLocation.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

using Util::ShaderCacheLocation::ResolveBase;
namespace fs = std::filesystem;

namespace
{
	struct TempDir
	{
		fs::path path = fs::temp_directory_path() / std::format("cs_cachelocation_{}", std::chrono::steady_clock::now().time_since_epoch().count());
		TempDir() { fs::create_directories(path); }
		~TempDir()
		{
			std::error_code ec;
			fs::remove_all(path, ec);
		}
	};
}

TEST_CASE("Shader cache stays in Data when no folder is set", "[shadercachelocation]")
{
	const auto base = ResolveBase({});
	CHECK((base.path / L"ShaderCache").generic_wstring() == L"Data/ShaderCache");
	CHECK(base.error.empty());
}

TEST_CASE("Configured shader cache folder is created and left clean", "[shadercachelocation]")
{
	TempDir temp;
	const auto wanted = temp.path / "cache" / "lab";
	const auto base = ResolveBase(wanted);
	CHECK(base.path == wanted);
	CHECK(base.error.empty());
	CHECK(fs::is_directory(wanted));
	CHECK(fs::is_empty(wanted));
}

TEST_CASE("Existing shader cache contents survive the write check", "[shadercachelocation]")
{
	TempDir temp;
	fs::create_directories(temp.path / "ShaderCache");
	std::ofstream(temp.path / "ShaderCache" / "Info.ini") << "[Cache]";
	CHECK(ResolveBase(temp.path).error.empty());
	CHECK(fs::file_size(temp.path / "ShaderCache" / "Info.ini") == 7);
}

TEST_CASE("Unusable shader cache folders fall back to Data with a reason", "[shadercachelocation]")
{
	TempDir temp;
	const auto file = temp.path / "file";
	std::ofstream(file) << "x";
	for (const fs::path& configured : { fs::path("relative/cache"), fs::path("//server/share/cache"), file, file / "below" }) {
		CAPTURE(configured);
		const auto base = ResolveBase(configured);
		CHECK(base.path == fs::path("Data"));
		CHECK_FALSE(base.error.empty());
	}
	CHECK_FALSE(fs::exists("relative"));
}
