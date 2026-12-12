// This file is part of UltraVNC.
// https://github.com/ultravnc/UltraVNC
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.

#include "RulesListView.h"

#include <CommCtrl.h>
#include "Ipv4AccessRule.h"
#include "SettingsManager.h"
#include "resource.h"

extern HINSTANCE hInstResDLL;

namespace {
constexpr size_t MaxRuleList = 1280;
constexpr size_t MaxAddressText = sizeof("255.255.255.255/32");

void GetRule(HWND list, int row, char* rule, int capacity)
{
	ListView_GetItemText(list, row, 2, rule, capacity);
}

void ShowError(HWND dialog, UINT resource)
{
	wchar_t text[128]{};
	LoadStringW(hInstResDLL, resource, text, ARRAYSIZE(text));
	SetDlgItemTextW(dialog, IDC_ERROR_TEXT, text);
}

INT_PTR CALLBACK EditRule(HWND dialog, UINT message, WPARAM wp, LPARAM lp)
{
	if (message == WM_INITDIALOG) {
		SetWindowLongPtr(dialog, GWLP_USERDATA, lp);
		return reinterpret_cast<RulesListView*>(lp)->onInitDialog(dialog);
	}
	auto* view = reinterpret_cast<RulesListView*>(GetWindowLongPtr(dialog, GWLP_USERDATA));
	if (message == WM_COMMAND && view)
		return view->onCommand(dialog, LOWORD(wp), HIWORD(wp));
	return FALSE;
}
}

RulesListView::RulesListView() = default;
RulesListView::~RulesListView() = default;

void RulesListView::init(HWND list)
{
	hListView = list;
	if (!hListView)
		return;
	ListView_DeleteAllItems(hListView);
	while (ListView_DeleteColumn(hListView, 0)) { }
	const UINT labels[] = {IDS_RULE_ACTION, IDS_RULE_ADDRESS};
	const int widths[] = {100, 300};
	for (int column = 0; column < 3; ++column) {
		wchar_t text[128]{};
		LVCOLUMNW definition{};
		definition.mask = LVCF_TEXT | LVCF_WIDTH;
		definition.pszText = text;
		if (column < 2) {
			LoadStringW(hInstResDLL, labels[column], text, ARRAYSIZE(text));
			definition.cx = widths[column];
		}
		SendMessageW(hListView, LVM_INSERTCOLUMNW, column, reinterpret_cast<LPARAM>(&definition));
	}
	char rules[MaxRuleList]{};
	strcpy_s(rules, settings->getAuthhosts());
	char* context = nullptr;
	for (const char* rule = strtok_s(rules, ":", &context); rule; rule = strtok_s(nullptr, ":", &context))
		addItem(rule);
}

void RulesListView::addItem(const char* rule)
{
	LVITEM item{};
	char label[] = "";
	item.mask = LVIF_TEXT;
	item.pszText = label;
	item.iItem = ListView_GetItemCount(hListView);
	const int row = ListView_InsertItem(hListView, &item);
	if (row >= 0)
		updateItem(row, rule);
}

void RulesListView::updateItem(int row, const char* rule)
{
	const UINT action = rule[0] == '+' ? IDS_RULE_ALLOW : rule[0] == '?' ? IDS_RULE_QUERY : IDS_RULE_DENY;
	wchar_t text[MaxRuleList]{};
	LoadStringW(hInstResDLL, action, text, ARRAYSIZE(text));
	LVITEMW item{};
	item.pszText = text;
	SendMessageW(hListView, LVM_SETITEMTEXTW, row, reinterpret_cast<LPARAM>(&item));
	if (rule[1])
		MultiByteToWideChar(CP_ACP, 0, rule + 1, -1, text, ARRAYSIZE(text));
	else
		LoadStringW(hInstResDLL, IDS_RULE_ALL_ADDRESSES, text, ARRAYSIZE(text));
	item.iSubItem = 1;
	SendMessageW(hListView, LVM_SETITEMTEXTW, row, reinterpret_cast<LPARAM>(&item));
	ListView_SetItemText(hListView, row, 2, const_cast<char*>(rule));
}

void RulesListView::selectItem(int row)
{
	if (row < 0)
		return;
	ListView_SetItemState(hListView, -1, 0, LVIS_SELECTED);
	ListView_SetItemState(hListView, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	ListView_EnsureVisible(hListView, row, FALSE);
	SetFocus(hListView);
}

void RulesListView::removeSelectedItem()
{
	const int row = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
	if (row >= 0 && ListView_DeleteItem(hListView, row))
		selectItem(row < ListView_GetItemCount(hListView) ? row : row - 1);
}

void RulesListView::moveItem(int offset)
{
	const int row = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
	const int destination = row + offset;
	if (row < 0 || destination < 0 || destination >= ListView_GetItemCount(hListView))
		return;
	char original[MaxRuleList]{}, neighbor[MaxRuleList]{};
	GetRule(hListView, row, original, ARRAYSIZE(original));
	GetRule(hListView, destination, neighbor, ARRAYSIZE(neighbor));
	updateItem(row, neighbor);
	updateItem(destination, original);
	selectItem(destination);
}

void RulesListView::moveUp() { moveItem(-1); }
void RulesListView::moveDown() { moveItem(1); }

void RulesListView::resetToAllowAll()
{
	ListView_DeleteAllItems(hListView);
	addItem("+");
}

void RulesListView::allowOnlyAddress()
{
	allowOnly = true;
	add();
	allowOnly = false;
}

bool RulesListView::onInitDialog(HWND dialog)
{
	const char action = isEdit ? oldrule[0] : '+';
	CheckDlgButton(dialog, action == '-' ? IDC_DENY : action == '?' ? IDC_QUERY : IDC_ALLOW, BST_CHECKED);
	if (isEdit)
		SetDlgItemTextA(dialog, IDC_FIRST_IP, oldrule + 1);
	SendDlgItemMessage(dialog, IDC_FIRST_IP, EM_SETLIMITTEXT, MaxAddressText - 1, 0);
	if (allowOnly) {
		wchar_t title[128]{};
		LoadStringW(hInstResDLL, IDS_RULE_ALLOW_ONLY_TITLE, title, ARRAYSIZE(title));
		SetWindowTextW(dialog, title);
		EnableWindow(GetDlgItem(dialog, IDC_DENY), FALSE);
		EnableWindow(GetDlgItem(dialog, IDC_QUERY), FALSE);
	}
	const auto icon = LoadIcon(GetModuleHandle(nullptr), MAKEINTRESOURCE(IDI_WINVNC));
	SendMessage(dialog, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
	SendMessage(dialog, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
	return true;
}

void RulesListView::add()
{
	isEdit = false;
	DialogBoxParam(hInstResDLL, MAKEINTRESOURCE(IDD_EDIT_IP_ACESS_CONTROL),
		GetAncestor(hListView, GA_ROOT), EditRule, reinterpret_cast<LPARAM>(this));
}

void RulesListView::edit()
{
	oldindex = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
	if (oldindex < 0)
		return;
	GetRule(hListView, oldindex, oldrule, ARRAYSIZE(oldrule));
	isEdit = true;
	DialogBoxParam(hInstResDLL, MAKEINTRESOURCE(IDD_EDIT_IP_ACESS_CONTROL),
		GetAncestor(hListView, GA_ROOT), EditRule, reinterpret_cast<LPARAM>(this));
}

void RulesListView::onOkButtonClick(HWND dialog)
{
	char address[MaxAddressText]{};
	GetDlgItemTextA(dialog, IDC_FIRST_IP, address, ARRAYSIZE(address));
	Ipv4AccessRule::Network network;
	if ((allowOnly && !address[0]) || !Ipv4AccessRule::Parse(address, network)) {
		ShowError(dialog, IDS_RULE_INVALID_ADDRESS);
		return;
	}
	char rule[MaxAddressText + 1]{};
	rule[0] = IsDlgButtonChecked(dialog, IDC_DENY) ? '-' : IsDlgButtonChecked(dialog, IDC_QUERY) ? '?' : '+';
	strcat_s(rule, address);
	if (allowOnly) {
		ListView_DeleteAllItems(hListView);
		addItem("-");
		addItem(rule);
	} else {
		const size_t current = strlen(getAuthHost());
		const size_t replaced = isEdit ? strlen(oldrule) : 0;
		const size_t delimiter = !isEdit && current ? 1 : 0;
		if (current - replaced + strlen(rule) + delimiter >= MaxRuleList) {
			ShowError(dialog, IDS_RULE_LIST_FULL);
			return;
		}
		if (isEdit)
			updateItem(oldindex, rule);
		else
			addItem(rule);
	}
	EndDialog(dialog, IDOK);
}

bool RulesListView::onCommand(HWND dialog, UINT command, UINT notification)
{
	if (notification != BN_CLICKED)
		return false;
	if (command == IDOK) {
		onOkButtonClick(dialog);
		return true;
	}
	if (command == IDCANCEL) {
		EndDialog(dialog, IDCANCEL);
		return true;
	}
	return false;
}

char* RulesListView::getAuthHost()
{
	static char rules[MaxRuleList];
	rules[0] = '\0';
	const int count = ListView_GetItemCount(hListView);
	for (int row = 0; row < count; ++row) {
		char rule[MaxRuleList]{};
		GetRule(hListView, row, rule, ARRAYSIZE(rule));
		if (row > 0)
			strcat_s(rules, ":");
		strcat_s(rules, rule);
	}
	return rules;
}
