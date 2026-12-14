#pragma once
#include <QString>

namespace desktop {
void SetEnglish(bool enabled);
bool English();
const char* Ui(const char* russian);
QString SwitchLabel(const QString& previous);
}  // namespace desktop
