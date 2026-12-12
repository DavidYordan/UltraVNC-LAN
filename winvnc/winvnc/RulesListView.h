// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//


#pragma once
#include "stdhdrs.h"

class RulesListView
{
private:
	void addItem(const char* rule);
	void selectItem(int index);
	void moveItem(int offset);
	HWND hListView = NULL;

	bool isEdit = false;
	bool allowOnly = false;
	char oldrule[1280];
	int oldindex;
	
public:
	RulesListView();
	~RulesListView();
	void init(HWND hListView);
	void removeSelectedItem();
	void moveUp();
	void moveDown();
	void updateItem(int index, const char* rule);
	void add();
	void edit();
	void resetToAllowAll();
	void allowOnlyAddress();
	bool onInitDialog(HWND hwnd);
	bool onCommand(HWND hwnd, UINT cID, UINT nID);
	void onOkButtonClick(HWND hwnd);
	char* getAuthHost();
};

