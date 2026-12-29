PLUGIN = avgweb
VDRINC ?= ../../../bewertung/build/inc284
CXXFLAGS ?= -O2 -fPIC -Wall -Wextra -Werror -std=gnu++17 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -DPLUGIN_NAME_I18N='"$(PLUGIN)"'
LDFLAGS ?=

SRCS = avgweb.cpp
OBJS = $(SRCS:.cpp=.o)

all: libvdr-$(PLUGIN).so.14

%.o: %.cpp json_util.h timer_match.h
	$(CXX) $(CXXFLAGS) -isystem $(VDRINC) -c $< -o $@

libvdr-$(PLUGIN).so.14: $(OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -shared $(OBJS) -o $@

clean:
	rm -f $(OBJS) libvdr-$(PLUGIN).so.14
