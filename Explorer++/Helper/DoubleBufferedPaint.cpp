// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "DoubleBufferedPaint.h"

DoubleBufferedPaint::DoubleBufferedPaint(HWND hwnd)
{
	m_hdc = wil::BeginPaint(hwnd, &m_paintDetails);
	RECT clientRect;
	if (!m_hdc || IsRectEmpty(&m_paintDetails.rcPaint) || !GetClientRect(hwnd, &clientRect))
	{
		return;
	}

	m_memDC.reset(CreateCompatibleDC(m_hdc.get()));
	if (!m_memDC)
	{
		return;
	}

	m_compatibleBitmap.reset(
		CreateCompatibleBitmap(m_hdc.get(), clientRect.right, clientRect.bottom));
	if (m_compatibleBitmap)
	{
		m_selectCompatibleBitmap = wil::SelectObject(m_memDC.get(), m_compatibleBitmap.get());
	}
}

DoubleBufferedPaint::~DoubleBufferedPaint()
{
	if (m_selectCompatibleBitmap)
	{
		const auto &rect = m_paintDetails.rcPaint;
		BitBlt(m_hdc.get(), rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
			m_memDC.get(), rect.left, rect.top, SRCCOPY);
	}
}

HDC DoubleBufferedPaint::GetDrawingDC() const
{
	return m_selectCompatibleBitmap ? m_memDC.get() : m_hdc.get();
}

RECT DoubleBufferedPaint::GetPaintRect() const
{
	return m_paintDetails.rcPaint;
}
