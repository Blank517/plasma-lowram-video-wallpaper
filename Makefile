CXX := g++
MOC := /usr/lib/qt6/moc
QSB := /usr/lib/qt6/bin/qsb

QT_VER := $(shell qmake6 -query QT_VERSION 2>/dev/null || echo 6.12.1)

CXXFLAGS := -std=c++20 -O2 -fPIC -Wall -Wextra \
	$(shell pkg-config --cflags Qt6Quick Qt6Qml Qt6Gui Qt6Core libavformat libavcodec libavutil) \
	-I/usr/include/qt6/QtGui/$(QT_VER) \
	-I/usr/include/qt6/QtGui/$(QT_VER)/QtGui

LDFLAGS := -shared \
	$(shell pkg-config --libs Qt6Quick Qt6Qml Qt6Gui Qt6Core libavformat libavcodec libavutil) \
	-lvulkan -lGL -ldl

BUILD_DIR := build
PKG_DIR := $(HOME)/.local/share/plasma/wallpapers/custom.lowram.video
NATIVE_DIR := $(PKG_DIR)/contents/ui/native

SRCS := src/SharedVideoDecoder.cpp \
        src/YuvVideoMaterial.cpp \
        src/LowRamVideoItem.cpp \
        src/Plugin.cpp

MOC_SRCS := $(BUILD_DIR)/moc_LowRamVideoItem.cpp \
            $(BUILD_DIR)/moc_Plugin.cpp

OBJS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SRCS)) \
        $(patsubst $(BUILD_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(MOC_SRCS))

TARGET := $(BUILD_DIR)/liblowramvideo.so
SHADERS := $(BUILD_DIR)/video.vert.qsb $(BUILD_DIR)/video.frag.qsb

.PHONY: all clean install

all: $(TARGET) $(SHADERS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

MOC_FLAGS := $(shell pkg-config --cflags-only-I Qt6Quick Qt6Qml Qt6Gui Qt6Core)

$(BUILD_DIR)/moc_%.cpp: src/%.h | $(BUILD_DIR)
	$(MOC) $(MOC_FLAGS) $< -o $@

$(BUILD_DIR)/%.o: src/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/moc_%.o: $(BUILD_DIR)/moc_%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CXX) $(OBJS) $(LDFLAGS) -o $@

$(BUILD_DIR)/video.vert.qsb: shaders/video.vert | $(BUILD_DIR)
	$(QSB) --qt6 -b -o $@ $<

$(BUILD_DIR)/video.frag.qsb: shaders/video.frag | $(BUILD_DIR)
	$(QSB) --qt6 -o $@ $<

install: all
	mkdir -p $(PKG_DIR)/contents/config $(PKG_DIR)/contents/ui $(NATIVE_DIR)
	cp -f $(TARGET) $(SHADERS) $(NATIVE_DIR)/
	cp -f pkg/metadata.json $(PKG_DIR)/
	cp -f pkg/contents/config/main.xml $(PKG_DIR)/contents/config/
	cp -f pkg/contents/ui/main.qml pkg/contents/ui/config.qml $(PKG_DIR)/contents/ui/
	cp -f pkg/contents/ui/native/qmldir $(NATIVE_DIR)/

clean:
	rm -rf $(BUILD_DIR)
