#include "Plugin.h"
#include "LowRamVideoItem.h"

#include <qqml.h>

void LowRamVideoPlugin::registerTypes(const char *uri) {
    qmlRegisterType<LowRamVideoItem>(uri, 1, 0, "LowRamVideoItem");
}
