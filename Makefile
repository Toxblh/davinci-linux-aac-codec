include .mk.defs

BASEDIR = ./

OBJDIR = build
BINDIR = bin
BUNDLE_DIR = aac_encoder_plugin.dvcp.bundle/Contents/Linux-x86-64

TARGET = $(BINDIR)/aac_encoder_plugin.dvcp

SRCS = plugin.cpp \
       audio_encoder.cpp \
       wrapper/host_api.cpp \
       wrapper/plugin_api.cpp

OBJS = $(SRCS:%.cpp=$(OBJDIR)/%.o)
DEPS = $(OBJS:.o=.d)

ifeq ($(OS_TYPE), Linux)
LDFLAGS = -shared -Wl,-rpath,'$$ORIGIN' -Wl,-z,origin
else
LDFLAGS = -dynamiclib
endif

LDLIBS = -lpthread -ldl $(FFMPEG_LIBS)

# Test host: a stand-alone program that loads the plugin the same way Resolve
# does, so the encoder can be exercised without starting Resolve.
TEST_HOST = $(BINDIR)/test_host

.PHONY: all bundle test-host test clean ffmpeg-info

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(OBJS) $(LDFLAGS) $(LDLIBS) -o $@

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c -o $@ $<

# Package the plugin into the bundle layout Resolve expects.
bundle: $(TARGET)
	@rm -rf aac_encoder_plugin.dvcp.bundle
	@mkdir -p $(BUNDLE_DIR)
	cp $(TARGET) $(BUNDLE_DIR)/
	@echo "Bundle created at $(BUNDLE_DIR)/aac_encoder_plugin.dvcp"

test-host: $(TEST_HOST)

$(TEST_HOST): tools/test_host.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -o $@ $< -ldl

test: $(TARGET) $(TEST_HOST)
	./tools/run_tests.sh

ffmpeg-info:
	@echo "libavcodec: $$(pkg-config --modversion libavcodec 2>/dev/null || echo '<not found>')"
	@echo "libavutil:  $$(pkg-config --modversion libavutil 2>/dev/null || echo '<not found>')"
	@echo "CXX:        $(CXX)"

clean:
	rm -rf $(OBJDIR)
	rm -rf $(BINDIR)
	rm -rf aac_encoder_plugin.dvcp.bundle

-include $(DEPS)
