#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace Util::ShaderCacheLocation
{
	inline constexpr std::wstring_view kDefaultBase = L"Data";

	struct Base
	{
		std::filesystem::path path;
		std::string error;  ///< Why the configured folder was rejected; empty when it is used or none is set.
	};

	/// Folder that holds ShaderCache, ShaderCache.Previous and ShaderCache.Swap: the configured
	/// one, created if missing, or Data when none is set or it cannot be written.
	inline Base ResolveBase(const std::filesystem::path& a_configured)
	{
		if (a_configured.empty())
			return { kDefaultBase, {} };
		if (!a_configured.is_absolute())
			return { kDefaultBase, "not an absolute path" };
		if (a_configured.wstring().find_first_not_of(L"/\\") >= 2)
			return { kDefaultBase, "network and device paths are not supported" };

		std::error_code ec;
		std::filesystem::create_directories(a_configured, ec);
		if (ec)
			return { kDefaultBase, "cannot create it: " + ec.message() };

		const auto probe = a_configured / L"ShaderCache.probe";
		bool written = false;
		{
			std::ofstream file(probe, std::ios::binary | std::ios::trunc);
			file << "probe";
			file.close();
			written = !file.fail();
		}
		std::filesystem::remove(probe, ec);
		if (!written)
			return { kDefaultBase, "cannot write to it" };
		return { a_configured.lexically_normal(), {} };
	}
}
