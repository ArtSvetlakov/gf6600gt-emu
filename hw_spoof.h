#pragma once

// Блокирует загрузку PhysXDevice.dll (GPU-ускорение PhysX),
// принудительно переводя расчёт физики на CPU и говорит игре что у нас старый атлон.
void InitHardwareSpoof();
