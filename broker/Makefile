CC = g++
## -MMD -MP: generate a .d file per object listing EVERY header it actually included.
## This is not tidiness. The prerequisite lists below used to be hand-maintained, and
## BrokerServer.o / BrokerClient.o did not list DigiParameters.h at all -- so adding a member
## to Reg left those objects compiled against the OLD layout while ClassDigitizer2Gen.o had the
## new one. The broker then died at startup with `std::length_error: basic_string::_M_create`,
## because sizeof(Digitizer2Gen) differed between the file that allocated it and the file that
## read its members. A layout mismatch is not a link error: the symbols match, the object LAYS
## OUT differently, so it only shows as memory corruption. That is the third recurrence of this
## class on this bench (AGENT.md 18m, 36) -- fix the mechanism, do not add one more line to
## remember.
CFLAGS = -std=c++17 -O2 -Wall -MMD -MP -I../core -I/usr/local/include
LDFLAGS = -lCAEN_FELib -lcurl -lzmq -lpthread

CORE = ../core
DIGI_OBJ = $(CORE)/ClassDigitizer2Gen.o
INFLUX_OBJ = $(CORE)/ClassInfluxDB.o

OUTDIR = ..

all: $(OUTDIR)/solaris-broker $(OUTDIR)/solaris-cli

#--- Core objects (shared, compile without Qt) ---
$(DIGI_OBJ): $(CORE)/ClassDigitizer2Gen.cpp $(CORE)/ClassDigitizer2Gen.h \
             $(CORE)/DigiParameters.h $(CORE)/macro.h $(CORE)/Hit.h \
             $(CORE)/RingBuffer.h $(CORE)/RawDecoder.h $(CORE)/LeanHit.h
	$(CC) $(CFLAGS) -c $< -o $@

$(INFLUX_OBJ): $(CORE)/ClassInfluxDB.cpp $(CORE)/ClassInfluxDB.h
	$(CC) $(CFLAGS) -c $< -o $@

#--- Broker objects ---
BrokerServer.o: BrokerServer.cpp BrokerServer.h BrokerProtocol.h $(CORE)/macro.h
	$(CC) $(CFLAGS) -c $<

BrokerClient.o: BrokerClient.cpp BrokerClient.h BrokerProtocol.h
	$(CC) $(CFLAGS) -c $<

#--- Executables (output to root) ---
$(OUTDIR)/solaris-broker: solaris-broker.cpp BrokerServer.o $(DIGI_OBJ) $(INFLUX_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(OUTDIR)/solaris-cli: solaris-cli.cpp BrokerClient.o $(DIGI_OBJ) $(INFLUX_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) -lreadline

clean:
	rm -f *.o *.d $(CORE)/*.o $(CORE)/*.d $(OUTDIR)/solaris-broker $(OUTDIR)/solaris-cli

.PHONY: all clean

## -MP makes each header a target with no recipe, so deleting a header does not break the build
## with "No rule to make target". -include is silent when the .d files do not exist yet (first
## build after a clean), which is what we want.
-include *.d
