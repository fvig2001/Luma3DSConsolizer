/*
*   This file is part of Luma3DS
*
*   This program is free software: you can redistribute it and/or modify
*   it under the terms of the GNU General Public License as published by
*   the Free Software Foundation, either version 3 of the License, or
*   (at your option) any later version.
*/

#pragma once

#include <3ds/types.h>

#define TITLE_ID_SERVER_PORT 4951

extern volatile bool titleIdServerEnabled;

extern bool titleIdAutoStart;

void TitleIdServer_LoadAutoStart(void);
void TitleIdServer_SetAutoStart(bool enabled);
Result TitleIdServer_Enable(void);
Result TitleIdServer_Disable(s64 timeout);
