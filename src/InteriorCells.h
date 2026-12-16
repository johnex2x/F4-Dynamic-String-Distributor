#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

namespace DSD
{
	// NiTArray::size counts occupied slots. The high-water mark at +0x12 includes holes
	// (OG NiTArray layout and docs/phaseE-namerefresh-proof.md fact 9 on AE).
	template <class Array>
	[[nodiscard]] auto InteriorCells(const Array& a_cells)
	{
		std::uint16_t used;
		std::memcpy(&used, reinterpret_cast<const std::byte*>(std::addressof(a_cells)) + 0x12, sizeof(used));
		return std::span{ a_cells.data(), std::min<std::size_t>(used, a_cells.capacity()) };
	}
}
