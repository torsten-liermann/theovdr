PLUGIN = skinavg
VDRINC ?= ../../../../bewertung/build/inc284
CXXFLAGS ?= -O2 -fPIC -Wall -Wextra -std=gnu++17 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -DPLUGIN_NAME_I18N='"$(PLUGIN)"'
LDFLAGS ?=

SRCS = skinavg.cpp theme.cpp draw.cpp track_format.cpp display_menu.cpp display_channel.cpp display_replay.cpp display_misc.cpp
OBJS = $(SRCS:.cpp=.o)

all: libvdr-$(PLUGIN).so.14

%.o: %.cpp theme.h draw.h track_format.h display_menu.h display_channel.h display_replay.h display_misc.h
	$(CXX) $(CXXFLAGS) -isystem $(VDRINC) -c $< -o $@

libvdr-$(PLUGIN).so.14: $(OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -shared $(OBJS) -lm -o $@

clean:
	rm -f $(OBJS) libvdr-$(PLUGIN).so.14
