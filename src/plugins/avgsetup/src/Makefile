PLUGIN = avgsetup
VDRINC ?= ../../../bewertung/build/inc284
CXXFLAGS ?= -O2 -fPIC -Wall -Wextra -Werror -std=gnu++17 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -DPLUGIN_NAME_I18N='"$(PLUGIN)"'
LDFLAGS ?=

SRCS = avgsetup.cpp dvbc_scanner.cpp channel_order.cpp provider_catalog.cpp qr_code.cpp wizard_osd.cpp
HDRS = dvbc_scanner.h channel_order.h provider_catalog.h qr_code.h wizard_osd.h
OBJS = $(SRCS:.cpp=.o)

all: libvdr-$(PLUGIN).so.14

%.o: %.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -isystem $(VDRINC) -c $< -o $@

libvdr-$(PLUGIN).so.14: $(OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -shared $(OBJS) -o $@

clean:
	rm -f $(OBJS) libvdr-$(PLUGIN).so.14
