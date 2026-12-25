#pragma once
#include <cstdint>

namespace Sailor::IdHex
{
	inline constexpr char Digits[] = "0123456789ABCDEF";

	constexpr int Decode(char c)
	{
		if (c >= '0' && c <= '9')
		{
			return c - '0';
		}
		if (c >= 'A' && c <= 'F')
		{
			return c - 'A' + 10;
		}
		if (c >= 'a' && c <= 'f')
		{
			return c - 'a' + 10;
		}
		return -1;
	}
}
