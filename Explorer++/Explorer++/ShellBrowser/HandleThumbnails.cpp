// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "ShellBrowserImpl.h"
#include "AppServices.h"
#include "IconFetcher.h"
#include "RuntimeHelper.h"
#include "../Helper/DpiCompatibility.h"
#include <thumbcache.h>

namespace
{

wil::unique_hbitmap GetThumbnail(PCIDLIST_ABSOLUTE pidl, UINT thumbnailSize)
{
	wil::com_ptr_nothrow<IShellItem> shellItem;
	if (FAILED(SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&shellItem))))
	{
		return nullptr;
	}

	wil::com_ptr_nothrow<IThumbnailCache> thumbnailCache;
	if (FAILED(CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&thumbnailCache))))
	{
		return nullptr;
	}

	wil::com_ptr_nothrow<ISharedBitmap> sharedBitmap;
	if (FAILED(thumbnailCache->GetThumbnail(shellItem.get(), thumbnailSize,
			WTS_EXTRACT | WTS_SCALETOREQUESTEDSIZE, &sharedBitmap, nullptr, nullptr)))
	{
		return nullptr;
	}

	HBITMAP bitmap;
	if (FAILED(sharedBitmap->GetSharedBitmap(&bitmap)))
	{
		return nullptr;
	}

	// The original bitmap is owned by ISharedBitmap.
	return wil::unique_hbitmap(
		static_cast<HBITMAP>(CopyImage(bitmap, IMAGE_BITMAP, 0, 0, LR_DEFAULTCOLOR)));
}

}

void ShellBrowserImpl::SetupThumbnailsView(int shellImageListType)
{
	m_directoryState.thumbnailsImageList.reset(
		ImageList_Create(m_thumbnailItemSize, m_thumbnailItemSize, ILC_COLOR32, 2, 32));
	SHGetImageList(shellImageListType, IID_PPV_ARGS(&m_directoryState.thumbnailsShellImageList));

	auto *iconFetcher = m_appServices->GetIconFetcher();
	m_directoryState.thumbnailFileIcon =
		GetThumbnailIconIndex(iconFetcher->GetDefaultIconIndex(DefaultIconType::File));
	m_directoryState.thumbnailFolderIcon =
		GetThumbnailIconIndex(iconFetcher->GetDefaultIconIndex(DefaultIconType::Folder));
	m_directoryState.thumbnailStopSource = std::make_unique<ScopedStopSource>();

	ListView_SetExtendedListViewStyleEx(m_listView, LVS_EX_DOUBLEBUFFER, LVS_EX_DOUBLEBUFFER);
	ListView_SetImageList(m_listView, m_directoryState.thumbnailsImageList.get(), LVSIL_NORMAL);
	InvalidateAllItemImages();
	ScheduleThumbnailColumnFit();
}

void ShellBrowserImpl::RemoveThumbnailsView()
{
	m_directoryState.thumbnailStopSource.reset();
	m_directoryState.thumbnailRequests.clear();
	m_directoryState.thumbnailIconIndices.clear();

	ListView_SetImageList(m_listView, nullptr, LVSIL_NORMAL);
	m_directoryState.thumbnailsImageList.reset();
	m_directoryState.thumbnailsShellImageList.reset();

	ListView_SetIconSpacing(m_listView, -1, -1);
	ListView_SetExtendedListViewStyleEx(m_listView, LVS_EX_DOUBLEBUFFER, 0);
}

void ShellBrowserImpl::InvalidateAllItemImages()
{
	int numItems = ListView_GetItemCount(m_listView);

	for (int i = 0; i < numItems; i++)
	{
		InvalidateIconForItem(i);
	}
}

void ShellBrowserImpl::ScheduleThumbnailColumnFit()
{
	if (!m_thumbnailColumnFitPending && IsThumbnailsViewMode(m_folderSettings.viewMode)
		&& m_folderSettings.autoArrangeEnabled && m_directoryState.thumbnailsImageList)
	{
		// Let the control finish updating its scrollbars before reading the client width.
		m_thumbnailColumnFitPending =
			PostMessage(m_listView, WM_APP_FIT_THUMBNAIL_COLUMNS, 0, 0) != FALSE;
	}
}

void ShellBrowserImpl::FitThumbnailColumns()
{
	if (!IsThumbnailsViewMode(m_folderSettings.viewMode) || !m_folderSettings.autoArrangeEnabled
		|| !m_directoryState.thumbnailsImageList)
	{
		return;
	}

	RECT rect;
	if (!GetClientRect(m_listView, &rect) || rect.right <= 0)
	{
		return;
	}

	int width = rect.right;
	int padding = DpiCompatibility::GetInstance().ScaleValue(m_listView, 16);
	int columns = std::max(1, width / (m_thumbnailItemSize + padding));
	int spacing = std::max(m_thumbnailItemSize, width / columns);
	auto currentSpacing = ListView_GetItemSpacing(m_listView, FALSE);

	if (spacing != LOWORD(currentSpacing))
	{
		ListView_SetIconSpacing(m_listView, spacing, HIWORD(currentSpacing));
		ListView_Arrange(m_listView, LVA_DEFAULT);
	}
}

int ShellBrowserImpl::RequestThumbnail(int itemIndex, int internalIndex)
{
	auto item = m_itemInfoMap.find(internalIndex);
	if (item == m_itemInfoMap.end() || !m_directoryState.thumbnailStopSource
		|| !m_directoryState.thumbnailsImageList)
	{
		return I_IMAGENONE;
	}

	auto [request, inserted] =
		m_directoryState.thumbnailRequests.try_emplace(internalIndex, m_thumbnailRequestId);
	if (inserted)
	{
		++m_thumbnailRequestId;
		RetrieveThumbnail(m_weakPtrFactory.GetWeakPtr(), item->second.pidlComplete, itemIndex,
			internalIndex, request->second);
	}

	return WI_IsFlagSet(item->second.wfd.dwFileAttributes, FILE_ATTRIBUTE_DIRECTORY)
		? m_directoryState.thumbnailFolderIcon
		: m_directoryState.thumbnailFileIcon;
}

concurrencpp::null_result ShellBrowserImpl::RetrieveThumbnail(WeakPtr<ShellBrowserImpl> weakSelf,
	PidlAbsolute pidl, int itemIndex, int internalIndex, uint64_t requestId)
{
	auto *runtime = weakSelf->m_appServices->GetRuntime();
	auto stopToken = weakSelf->m_directoryState.thumbnailStopSource->GetToken();
	int thumbnailSize = weakSelf->m_thumbnailItemSize;

	co_await ResumeOnComStaThread(runtime);

	if (stopToken.stop_requested())
	{
		co_return;
	}

	auto bitmap = GetThumbnail(pidl.Raw(), thumbnailSize);
	int iconIndex = -1;
	if (!bitmap && !stopToken.stop_requested())
	{
		SHFILEINFO info = {};
		if (SHGetFileInfo(reinterpret_cast<LPCTSTR>(pidl.Raw()), 0, &info, sizeof(info),
				SHGFI_PIDL | SHGFI_SYSICONINDEX))
		{
			iconIndex = info.iIcon;
		}
	}

	if (stopToken.stop_requested())
	{
		co_return;
	}

	co_await ResumeOnUiThread(runtime);

	if (!stopToken.stop_requested() && weakSelf)
	{
		weakSelf->ProcessThumbnailResult(itemIndex, internalIndex, requestId, bitmap.get(),
			iconIndex);
	}
}

void ShellBrowserImpl::ProcessThumbnailResult(int itemIndex, int internalIndex, uint64_t requestId,
	HBITMAP bitmap, int iconIndex)
{
	auto request = m_directoryState.thumbnailRequests.find(internalIndex);
	if (request == m_directoryState.thumbnailRequests.end() || request->second != requestId)
	{
		return;
	}

	m_directoryState.thumbnailRequests.erase(request);

	LVITEM item = {};
	item.mask = LVIF_PARAM;
	item.iItem = itemIndex;
	if (!ListView_GetItem(m_listView, &item) || item.lParam != internalIndex)
	{
		auto index = LocateItemByInternalIndex(internalIndex);
		if (!index)
		{
			return;
		}

		item.iItem = *index;
	}

	int imageIndex =
		bitmap ? AddThumbnailImage(bitmap, nullptr, {}) : GetThumbnailIconIndex(iconIndex);
	if (imageIndex >= 0)
	{
		item.mask = LVIF_IMAGE;
		item.iImage = imageIndex;
		ListView_SetItem(m_listView, &item);
	}
}

int ShellBrowserImpl::GetThumbnailIconIndex(int shellIconIndex)
{
	auto *imageList = m_directoryState.thumbnailsShellImageList.get();
	if (!imageList || shellIconIndex < 0)
	{
		return I_IMAGENONE;
	}

	auto cached = m_directoryState.thumbnailIconIndices.find(shellIconIndex);
	if (cached != m_directoryState.thumbnailIconIndices.end())
	{
		return cached->second;
	}

	int width;
	int height;
	wil::unique_hicon icon;
	if (FAILED(imageList->GetIconSize(&width, &height))
		|| FAILED(imageList->GetIcon(shellIconIndex, ILD_NORMAL, icon.put())))
	{
		return I_IMAGENONE;
	}

	int index = AddThumbnailImage(nullptr, icon.get(), { width, height });
	if (index >= 0)
	{
		m_directoryState.thumbnailIconIndices.emplace(shellIconIndex, index);
	}

	return index;
}

int ShellBrowserImpl::AddThumbnailImage(HBITMAP thumbnail, HICON icon, SIZE iconSize) const
{
	auto imageList = m_directoryState.thumbnailsImageList.get();
	if (!imageList)
	{
		return I_IMAGENONE;
	}

	auto dc = wil::GetDC(m_listView);
	wil::unique_hdc backingDC(dc ? CreateCompatibleDC(dc.get()) : nullptr);
	wil::unique_hbitmap backingBitmap(
		dc ? CreateCompatibleBitmap(dc.get(), m_thumbnailItemSize, m_thumbnailItemSize) : nullptr);
	wil::unique_hbrush background(CreateSolidBrush(ListView_GetBkColor(m_listView)));
	if (!backingDC || !backingBitmap || !background)
	{
		return I_IMAGENONE;
	}

	{
		auto selectBacking = wil::SelectObject(backingDC.get(), backingBitmap.get());
		RECT rect = { 0, 0, m_thumbnailItemSize, m_thumbnailItemSize };
		if (!selectBacking || !FillRect(backingDC.get(), &rect, background.get()))
		{
			return I_IMAGENONE;
		}

		if (thumbnail)
		{
			wil::unique_hdc thumbnailDC(CreateCompatibleDC(backingDC.get()));
			BITMAP bitmap;
			if (!thumbnailDC || !GetObject(thumbnail, sizeof(bitmap), &bitmap))
			{
				return I_IMAGENONE;
			}

			auto selectThumbnail = wil::SelectObject(thumbnailDC.get(), thumbnail);
			if (!selectThumbnail
				|| !BitBlt(backingDC.get(), (m_thumbnailItemSize - bitmap.bmWidth) / 2,
					(m_thumbnailItemSize - bitmap.bmHeight) / 2, bitmap.bmWidth, bitmap.bmHeight,
					thumbnailDC.get(), 0, 0, SRCCOPY))
			{
				return I_IMAGENONE;
			}
		}
		else
		{
			int width = std::min<int>(iconSize.cx, m_thumbnailItemSize);
			int height = std::min<int>(iconSize.cy, m_thumbnailItemSize);
			if (!DrawIconEx(backingDC.get(), (m_thumbnailItemSize - width) / 2,
					(m_thumbnailItemSize - height) / 2, icon, width, height, 0, nullptr, DI_NORMAL))
			{
				return I_IMAGENONE;
			}
		}
	}

	return ImageList_Add(imageList, backingBitmap.get(), nullptr);
}
