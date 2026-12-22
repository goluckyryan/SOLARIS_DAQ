#include "ClassDigitizer2Gen.h"

#include <cstring>
#include <cstdlib>   // strtol / atoi / atof -- the setting-file parser
#include <cerrno>    // errno, for strtol's range report
#include <climits>   // INT_MAX, the one bound an id has to fit to be an int again
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sys/stat.h>

Digitizer2Gen::Digitizer2Gen(){  
  //printf("======== %s \n",__func__);
  Initialization();
}

Digitizer2Gen::~Digitizer2Gen(){
  printf("========Digitizer2Gen::%s (%d)\n",__func__, serialNumber);
  if(isConnected ) CloseDigitizer();

  /// hit is allocated by SetDataFormat() and was never freed here, so every digitizer leaked its
  /// whole Hit on destruction: 97 KB of probe arrays under the DPP formats, and 20 MB under Raw
  /// because of the blob buffer. CloseDigitizers() deletes every board, so an open/close cycle on
  /// 20 boards in Raw leaked ~400 MB. ~Hit() releases everything it owns.
  /// Safe here: MainWindow::CloseDigitizers() joins the read thread before deleting the digitizer,
  /// and ReadDataThread::run() is the only other thing that touches hit.
  if( hit ){ delete hit; hit = NULL; }
}

void Digitizer2Gen::Initialization(){
  //printf("======== %s \n",__func__);

  handle = 0;
  ep_handle = 0;
  ep_folder_handle = 0;
  stat_handle = 0;
  isConnected = false;
  isDummy = false;

  serialNumber = 0;
  FPGAType = "";
  isPSD = false;
  isSupportedFw = false;
  nChannels = 0;
  tick2ns = 0;
  CupVer = 0;
  /// FPGAVer was the only scalar this function missed. It is assigned in exactly one place --
  /// OpenDigitizer's `FPGAVer = atoi(ReadValue(FPGA_firmwareVersion))` -- so on any path that does
  /// not read a live board it is never written at all, and Initialization() IS the constructor
  /// body, so nothing else zeroes it. SetDummy() does not set it, and OpenDigitizer's FAILURE path
  /// calls SetDummy() after that read was skipped. Measured: two dummies in one process came up as
  /// FPGAVer 0 and 24368 (0x5F30 = the ASCII bytes "_0", leftover heap), and because
  /// CheckDigitizersCanCopy() compares GetFPGAVersion(), the second board looked like a DIFFERENT
  /// firmware revision -- "Copy Board Settings" stayed greyed out depending on what the allocator
  /// handed back. The same uninitialised value reaches the run record as <Bd:FPGAVer>
  /// (GUI/mainwindow.cpp:3376) and every remote client as the packed board info
  /// (broker/BrokerServer.cpp:332). PRESENT ON BOTH BRANCHES: master's Initialization() omits it
  /// identically, and so does the merge-base -- this is a find, not a port. update_from_master.md §4l.
  FPGAVer = 0;

  outFileIndex = 0;
  FinishedOutFilesSize = 0;
  fileWriteError = false;
  droppedHitCount = 0;
  dataStartIdentifier = 0xAAA0;
  outFile = NULL;
  outFileSize = 0;

  hit = NULL;

  acqON = false;


  settingFileName = "";

  boardSettings = PHA::DIG::AllSettings;
  SetChSettingTable(PHA::CH::AllSettings);
  for( int index = 0 ; index < 4; index ++) {
    VGASetting[index] = PHA::VGA::VGAGain;
    LVDSSettings[index] = PHA::LVDS::AllSettings;
  }
  for( int idx = 0; idx < 16; idx ++){
    InputDelay[idx] = PHA::GROUP::InputDelay;
  }

  //build map
  for( int i = 0; i < (int) PHA::DIG::AllSettings.size(); i++) boardMap[PHA::DIG::AllSettings[i].GetPara()] = i;
  for( int i = 0; i < (int) PHA::LVDS::AllSettings.size(); i++) LVDSMap[PHA::LVDS::AllSettings[i].GetPara()] = i;
  for( int i = 0; i < (int) PHA::CH::AllSettings.size(); i++) chMap[PHA::CH::AllSettings[i].GetPara()] = i;


}

void Digitizer2Gen::SetDummy(unsigned int sn, unsigned short nCh, std::string fpga,
                             std::string model, unsigned int cupVer){

  isDummy = true;
  serialNumber = sn;
  nChannels = nCh;
  FPGAType = fpga;
  /// Model and firmware date, when the caller knows them (DigiManager in broker mode does: the
  /// daemon reports both in the board info). Left alone otherwise, because the standalone dummy is
  /// an UNREACHABLE board -- nothing has ever told us what it is, and inventing a model here would
  /// be worse than an empty one.
  ///
  /// What they decide is which settings EXIST: SaveSettingsToFile() only writes the InputDelay lines
  /// for a CupVer from 2023091800 on and not a VX2730, and the VGA lines only for a VX2745 in PHA, so
  /// RegForId() has to apply the same two gates or it reads those ids as differences on a board that
  /// cannot have them. In broker mode that meant a settings file from such a board diffed short.
  if( !model.empty() ) ModelName = model;
  if( cupVer != 0 )    CupVer   = cupVer;
  /// derived from the argument, not hardcoded: unlike master, our SetDummy() takes the firmware
  /// type, so a PSD dummy must not be decoded as PHA.
  isPSD = ( fpga == DPPType::PSD );
  isSupportedFw = ( fpga == DPPType::PHA || isPSD );

  // Rebuild settings arrays and maps for the correct FPGA type
  if( fpga == DPPType::PSD ){
    boardSettings = PSD::DIG::AllSettings;
    SetChSettingTable(PSD::CH::AllSettings);
    for( int i = 0; i < 4; i++ ) {
      VGASetting[i] = PSD::VGA::VGAGain;
      LVDSSettings[i] = PSD::LVDS::AllSettings;
    }
    for( int i = 0; i < 16; i++ ) InputDelay[i] = PSD::GROUP::InputDelay;

    boardMap.clear(); LVDSMap.clear(); chMap.clear();
    for( int i = 0; i < (int) PSD::DIG::AllSettings.size(); i++) boardMap[PSD::DIG::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PSD::LVDS::AllSettings.size(); i++) LVDSMap[PSD::LVDS::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PSD::CH::AllSettings.size(); i++) chMap[PSD::CH::AllSettings[i].GetPara()] = i;
  }
  // PHA is already set by Initialization(), no need to redo
}

//########################################### Handles functions
uint64_t Digitizer2Gen::GetHandle(const char * parameter){
  
  uint64_t par_handle;
  int ret = CAEN_FELib_GetHandle(handle, parameter, &par_handle);
  if(ret != CAEN_FELib_Success) {
    ErrorMsg(__func__, ret);
    return 0;
  }
  return par_handle;

}

uint64_t Digitizer2Gen::GetParentHandle(uint64_t handle){
  uint64_t par_handle;
  int ret = CAEN_FELib_GetParentHandle(handle, NULL, &par_handle);
  if(ret != CAEN_FELib_Success) {
    ErrorMsg(__func__, ret);
    return 0;
  }
  return par_handle;
}

std::string Digitizer2Gen::GetPath(uint64_t handle){
  char path[256];
  int ret = CAEN_FELib_GetPath(handle, path);
  if(ret != CAEN_FELib_Success) {
    ErrorMsg(__func__, ret);
    return "Error";
  }
  return path;
  
}

//########################################### Read Write

/// Look-up only: operator[] would INSERT on a miss, which mutates (and can rehash) the map from
/// whichever thread happens to ask. Callers must handle the -1.
static int LookUp(const std::unordered_map<std::string, int> & map, const std::string & key){
  auto it = map.find(key);
  return ( it == map.end() ) ? -1 : it->second;
}

int Digitizer2Gen::FindIndex(const Reg para){
  switch (para.GetType() ){
    case TYPE::CH: return LookUp(chMap, para.GetPara());
    case TYPE::DIG: return LookUp(boardMap, para.GetPara());
    case TYPE::VGA: return 0;
    case TYPE::LVDS: return LookUp(LVDSMap, para.GetPara());
    case TYPE::GROUP : return 0;
  }
  return -1;
}

/// GetValue with the return code handed out separately. ReadValue() reports a failed read by
/// RETURNING ITS TEXT ("not connected", "Command error", any FELib message), which is fine for a
/// human reading stdout and fatal for anything comparing that string against a written value:
/// the write-verification would report a mismatch for a read that never happened.
/// master:6b5b8d4.
int Digitizer2Gen::ReadRaw(const char * parameter, std::string & out, bool verbose){
  if( !isConnected ){ out = "not connected"; return CAEN_FELib_GenericError; }
  //printf(" %s|%s \n", __func__, parameter);
  char retValue[256] = {0};
  int ret = CAEN_FELib_GetValue(handle, parameter, retValue);
  if (ret != CAEN_FELib_Success) {
    printf("  %s|%d|%-45s| read fail\n", __func__, serialNumber, parameter);
    out = ErrorMsg(__func__, ret);
    return ret;
  }
  if( verbose ) printf("  %s|%d|%-45s:%s\n", __func__, serialNumber, parameter, retValue);
  if( ModelName == "VX2730" && (strstr(parameter, "ChPreTriggerT") != nullptr
                             || strstr(parameter, "ChRecordLengthT") != nullptr
                             || strstr(parameter, "CFDDelayT") != nullptr
                             || strstr(parameter, "GateLongLengthT") != nullptr
                             || strstr(parameter, "GateShortLengthT") != nullptr
                             || strstr(parameter, "GateOffsetT") != nullptr )){
    out = std::to_string(atoi(retValue) * 4);   /// the tick-scaled answer, as ReadValue always returned it
  }else{
    out = retValue;
  }
  return CAEN_FELib_Success;
}

std::string Digitizer2Gen::ReadValue(const char * parameter, bool verbose, int * status){
  if( status ) *status = CAEN_FELib_GenericError;
  std::string ans;
  int ret = ReadRaw(parameter, ans, verbose);
  if( status ) *status = ret;
  return ans;
}

std::string Digitizer2Gen::ReadValue(const Reg para, int ch_index,  bool verbose, int * status){
  std::string ans;
  int ret = ReadRaw(para.GetFullPara(ch_index, nChannels).c_str(), ans, verbose);
  if( status ) *status = ret;
  /// A failed read returns the error text to the caller, but it must NEVER land in the cache:
  /// the panels would display it and the per-run SaveSettingsToFile snapshot would record it as
  /// the setting. master:6b5b8d4.
  if( ret != CAEN_FELib_Success ) return ans;

  int index = FindIndex(para);
  if( index < 0 ) return ans; // unknown parameter, nothing to cache
  /// All four indexed cases are bounded, not just CH. ch_index defaults to -1, and the VGA, LVDS
  /// and GROUP arrays are 4, 4 and 16 long -- far shorter than the channel counts that reach here.
  switch( para.GetType()){
    case TYPE::CH  : if( ch_index >= 0 && ch_index < MaxNumberOfChannel && index < (int) chValue[ch_index].size() ) chValue[ch_index][index] = ans; break;
    case TYPE::DIG : if( index < (int) boardSettings.size() ) boardSettings[index].SetValue(ans); break;
    case TYPE::VGA : if( ch_index >= 0 && ch_index < 4 ) VGASetting[ch_index].SetValue(ans); break;
    case TYPE::LVDS: if( ch_index >= 0 && ch_index < 4 && index < (int) LVDSSettings[ch_index].size() ) LVDSSettings[ch_index][index].SetValue(ans);break;
    case TYPE::GROUP: if( ch_index >= 0 && ch_index < MaxNumberOfGroup ) InputDelay[ch_index].SetValue(ans); break;
  }
  
  //printf("%s | %s | index %d | %s \n", para.GetFullPara(ch_index).c_str(), ans.c_str(), index, chSettings[ch_index][index].GetValue().c_str());

  return ans;
}

/// The value WriteValue will actually send. Integer parameters only: a FLOAT register is left
/// alone so a fractional setting survives to the board (EnergyFilterFineGain is FLOAT,
/// DigiParameters.h:513 -- clamping it would put P33's decimal back through the window).
///
/// Extracted from a lambda that lived inside WriteValue(const char*), which meant the clamped
/// result was DESTROYED on return: the typed WriteValue then cached its own raw argument, so the
/// panel, GetSettingValueFromMemory() and the per-run settings file all recorded a value the board
/// never had. master:6b5b8d4 (P31).
///
/// Idempotent -- ClampToRange(ClampToRange(x)) == ClampToRange(x) -- which is what lets the typed
/// WriteValue clamp once and then compare the board against that same string.
std::string Digitizer2Gen::ClampToRange(const char * parameter, std::string value){
  const char * parName = strrchr(parameter, '/');
  if( parName ) parName++; else parName = parameter;

  /// The name->index maps exist for exactly this. Scanning the table with string compares was a
  /// second, divergent way of finding a parameter, and it ran on every write.
  const bool isCh = strstr(parameter, "/ch/") != nullptr;
  const std::unordered_map<std::string, int> & map = isCh ? chMap : boardMap;
  /// P17: this used to read chSettings[0], "the template every channel's array is assigned
  /// from". Same ranges, one fewer indirection -- and the comment that justified index 0 is gone
  /// because there is no longer a choice of index. §10c-4 asked for P17 and P31 to be reviewed
  /// together for exactly this line; reviewed, and ClampToRange's behaviour is unchanged.
  const std::vector<Reg> & settings = isCh ? chSettingTable : boardSettings;

  const int index = LookUp(map, parName);
  if( index < 0 || index >= (int) settings.size() ) return value;
  const Reg & reg = settings[index];
  if( reg.GetAnswerType() != ANSTYPE::INTEGER ) return value;
  const auto & answers = reg.GetAnswers();
  if( answers.size() < 3 ) return value;
  long long minVal = atoll(answers[0].first.c_str());
  long long maxVal = atoll(answers[1].first.c_str());
  long long step   = atoll(answers[2].first.c_str());
  /// Round, do not truncate. atoll() -- what this lambda used, and what master's extracted
  /// ClampToRange still uses -- TRUNCATES the fraction and then ROUNDS to the step, which is two
  /// different policies in one function: with step 1 a request of "1.9" became 1 here, while a
  /// request of "1.4" with step 8 became 0. A register that cannot hold a fraction should get the
  /// NEAREST integer, consistently. strtod+llround does that and still lands "0.001" on 0.
  /// Deliberate deviation from master:6b5b8d4 -- see update_from_master.md §3d.
  long long val    = std::llround(strtod(value.c_str(), nullptr));
  if( val < minVal ) val = minVal;
  if( val > maxVal ) val = maxVal;
  if( step > 0 ) val = ((val - minVal + step/2) / step) * step + minVal;
  std::string out = std::to_string(val);
  /// A clamp that changes the value is the silent-clamp trap this bench's hardest rule is about
  /// ("OK" means accepted, never set). Say so on the same channel as WriteError|, so a caller
  /// that only checks the bool still has the truth in the log.
  if( out != value )
    printf("ClampNotice|%d|%-45s| asked %s, sending %s\n", serialNumber, parameter,
           value.c_str(), out.c_str());
  return out;
}

/// The board write itself, for a value already clamped to range and step. Split from
/// WriteValue(const char*) so the typed overload can clamp once, verify, and cache exactly what
/// was sent -- with one function there was no way to pass the clamped value down. master:ab52d29.
bool Digitizer2Gen::SendToBoard(const char * parameter, std::string value, bool verbose){
  if( !isConnected ) return false;

  /// Refuse BEFORE touching the board when it cannot accept the write.
  ///
  /// This is the single funnel BOTH WriteValue overloads use, and that placement is the whole
  /// point: the broker handler and the CLI pass a PATH and never reach the Reg overload, so a
  /// guard put only in the Reg overload would protect standalone and leave this branch's PRIMARY
  /// path unprotected. (My first attempt did exactly that.)
  ///
  /// The board refuses these writes anyway -- measured on VX2745 SN 32575 with ACQ running:
  /// SelfTriggerWidth, EnergyFilterFlatTopT and ErrorFlagMask each failed; with ACQ stopped the
  /// same writes were accepted. So this cannot break a write that used to work. What it buys is
  /// the CAUSE, named, and the board is never poked with something that cannot land.
  /// master:3168f7c.
  ///
  /// Unresolvable paths (a parameter no table holds) are ALLOWED: absence of metadata is not
  /// evidence of a restriction, and refusing them would break writes that work today.
  if( const Reg * reg = RegForPath(parameter) ){
    if( !CanWriteNow(*reg) ){
      printf("WriteRefused|%d|%-45s| cannot be changed while acquisition is running\n",
             serialNumber, parameter);
      lastWriteError = "cannot be changed while acquisition is running";
      return false;
    }
  }
  if( verbose) printf(" %s|%d|%-45s|%s|\n", __func__, serialNumber, parameter, value.c_str());

  if( ModelName == "VX2730" && (strstr(parameter, "ChPreTriggerT") != nullptr
                             || strstr(parameter, "ChRecordLengthT") != nullptr
                             || strstr(parameter, "CFDDelayT") != nullptr
                             || strstr(parameter, "GateLongLengthT") != nullptr
                             || strstr(parameter, "GateShortLengthT") != nullptr
                             || strstr(parameter, "GateOffsetT") != nullptr )){
    value = std::to_string(atoi(value.c_str()) / 4);
  }
  int ret = CAEN_FELib_SetValue(handle, parameter, value.c_str());
  if (ret != CAEN_FELib_Success) {
    printf("WriteError|%s||%s|\n", parameter, value.c_str());
    ErrorMsg(__func__, ret);
    return false;
  }
  return true;
}

bool Digitizer2Gen::WriteValue(const char * parameter, std::string value, bool verbose){
  return SendToBoard(parameter, ClampToRange(parameter, value), verbose);
}

/// Does the board's read-back mean the same setting as what was written? The board does not echo
/// our text: it may print a number in another format ("50" vs "50.000000", "0xFF" vs "255"),
/// reorder or respace a multi-select ("TrgIn | SwTrg" vs "SwTrg|TrgIn"), change case, or round a
/// float to its hardware step. Compare by meaning, per answer type.
///
/// A bare != would reject a SUCCESSFUL write on every one of those. That is not hypothetical:
/// master measured it live (AGENT.md §13f, READBACK-CASE) and this branch's own wildcard-path
/// comment (BrokerServer.cpp:366) exists because of a related false alarm. master:6b5b8d4 (P32).
/// Parse a leading number; false if the string does not start with one.
static bool sscan(const std::string & s, double & out){
  char * end = nullptr;
  out = strtod(s.c_str(), &end);
  return end != s.c_str();
}

/// Both sides parse as numbers and mean the same thing, within `tol`.
static bool NumEqual(const std::string & a, const std::string & b, double tol){
  auto parseNum = [](const std::string & s, double & out) {
    char * end = nullptr;
    out = strtod(s.c_str(), &end);
    return end != s.c_str();
  };
  double x, y;
  if( !parseNum(a, x) || !parseNum(b, y) ) return false;
  return std::fabs(x - y) <= tol;
}

static bool IntEqual(const std::string & a, const std::string & b){
  auto parseInt = [](const std::string & s, unsigned long long & out) {
    char * end = nullptr;
    out = strtoull(s.c_str(), &end, 0); // base 0: accepts 0x.. hex and decimal
    return end != s.c_str() && *end == '\0';
  };
  unsigned long long x, y;
  return parseInt(a, x) && parseInt(b, y) && x == y;
}

/// Lower-case, whitespace-free, pipe-separated tokens in sorted order: makes
/// "TrgIn | SwTrg" and "SwTrg|TrgIn" the same string.
static bool TokensEqual(const std::string & a, const std::string & b){
  auto normalize = [](const std::string & s) {
    std::vector<std::string> items;
    std::string cur;
    for( char c : s + "|" ){
      if( c == '|' ){
        if( !cur.empty() ) items.push_back(cur);
        cur.clear();
      }else if( !isspace((unsigned char) c) ){
        cur += (char) tolower((unsigned char) c);
      }
    }
    std::sort(items.begin(), items.end());
    std::string out;
    for( auto & it : items ) out += it + "|";
    return out;
  };
  return normalize(a) == normalize(b);
}

bool Digitizer2Gen::SameSetting(const Reg & para, const std::string & wrote, const std::string & back){
  switch( para.GetAnswerType() ){
    case ANSTYPE::INTEGER:
    case ANSTYPE::FLOAT: {
      double w = 0, b = 0;
      /// Neither side parsing, or only one parsing, is not a numeric comparison at all: fall
      /// back to exact text, which is what master does. (A bare atof of a non-number is 0, so
      /// "0" vs "abc" would otherwise look equal.)
      if( !sscan(wrote, w) || !sscan(back, b) ) return wrote == back;
      /// An INTEGER register can read back at the board's own resolution: DCOffset written as 50
      /// reads 50.001. It matches if it rounds to what was written.
      if( para.GetAnswerType() == ANSTYPE::INTEGER ) return std::llround(w) == std::llround(b);
      /// A FLOAT register is rounded by the board to its step (e.g. 74.074 ps): accept anything
      /// within half a step.
      double tol = 1e-6 * std::max(1.0, std::fabs(w));
      if( para.GetAnswers().size() >= 3 ){
        tol = std::max(tol, std::fabs(atof(para.GetAnswers()[2].first.c_str())) / 2 + 1e-9);
      }
      return NumEqual(wrote, back, tol);
    }
    case ANSTYPE::BYTE:
    case ANSTYPE::BINARY:
      if( IntEqual(wrote, back) ) return true;
      return TokensEqual(wrote, back);
    default:
      return TokensEqual(wrote, back);
  }
}

/// A path this table does not know: no Reg, so no answer type, so no correct comparison. An exact
/// string compare here is the READBACK-CASE false alarm waiting to happen -- the board prints
/// "50.000000" for what the client wrote as "50" and we would report a mismatch for a write that
/// worked, which is a WORSE bug than staying quiet about a mismatch we cannot characterise.
/// Accept if the two agree numerically or as token sets; call it a mismatch only when both
/// readings are unambiguous and differ. AGENT.md §13f.
bool Digitizer2Gen::UnknowableMeansSame(const std::string & wrote, const std::string & back){
  if( wrote == back ) return true;
  double w = 0, b = 0;
  const bool wNum = sscan(wrote, w), bNum = sscan(back, b);
  if( wNum && bNum ){
    // No step available, so allow the board its own formatting: equal to ~6 significant digits,
    // or equal once rounded, which is how an INTEGER register reads back at board resolution.
    const double tol = 1e-6 * std::max(1.0, std::fabs(w));
    if( NumEqual(wrote, back, tol) ) return true;
    if( std::llround(w) == std::llround(b) ) return true;
    return false;
  }
  if( wNum != bNum ) return false;          // one numeric, one not: genuinely different
  return TokensEqual(wrote, back);          // both textual: case / spacing / order may differ
}

/// SameSetting for a caller that has a PATH and no Reg -- the broker's REQ_WRITE_VALUE handler,
/// which takes whatever string the client sent. Resolves the path the way SetSettingValueFromPath
/// does, then delegates. An unresolvable path is NOT a mismatch: fall back to an exact compare so
/// a name this table does not know cannot fail a write that the board accepted.
/// Resolve a device-tree PATH (/par/X, /ch/N/par/X, /vga/N/par/X, ...) to the board's own table
/// entry, or null when the path names something no table holds. The path overloads of WriteValue
/// and the broker's handler only ever have a string, so this is what lets a path-based write see
/// metadata that lives on a Reg (setinrun, answer type). Extracted so SameSettingForPath and the
/// run-lock check can never disagree about which table a path means.
const Reg * Digitizer2Gen::RegForPath(const char * parameter) const {
  const std::string path(parameter);
  const char * parName = strrchr(parameter, '/');
  const std::string name(parName ? parName + 1 : parameter);

  if( path.rfind("/par/", 0) == 0 ){
    int i = LookUp(boardMap, name);
    if( i >= 0 && i < (int) boardSettings.size() ) return &boardSettings[i];
    return nullptr;
  }
  if( path.rfind("/ch/", 0) == 0 ){
    int i = LookUp(chMap, name);
    /// setinrun belongs to the PARAMETER, not the channel, and since P17 there is exactly one
    /// place for it to live. ReadSetInRunFlags() fills it from the device tree per parameter.
    if( i >= 0 && i < (int) chSettingTable.size() ) return &chSettingTable[i];
    return nullptr;
  }
  if( path.rfind("/vga/", 0) == 0 )   return &VGASetting[0];
  if( path.rfind("/group/", 0) == 0 ) return &InputDelay[0];
  if( path.rfind("/lvds/", 0) == 0 ){
    int i = LookUp(LVDSMap, name);
    if( i >= 0 && i < (int) LVDSSettings[0].size() ) return &LVDSSettings[0][i];
  }
  return nullptr;
}

bool Digitizer2Gen::SameSettingForPath(const char * parameter, const std::string & wrote,
                                       const std::string & back) const {
  const Reg * reg = RegForPath(parameter);
  /// Unresolvable means there is no answer type to compare BY. That is NOT a mismatch --
  /// UnknowableMeansSame is what stops a wildcard write reporting a failure that did not happen.
  if( !reg ) return UnknowableMeansSame(wrote, back);
  return SameSetting(*reg, wrote, back);
}

Digitizer2Gen::ChangeLogger Digitizer2Gen::changeLogger;

/// How many indices a ch_index of -1 covers for this parameter type (0 = a board setting).
/// Same switch as the verify loop in WriteValueImpl -- deliberately duplicated rather than shared,
/// because that one is inside a lambda that only runs on a real board.
static int ChangeIndexCount(const Reg & para, int nChannels){
  switch( para.GetType() ){
    case TYPE::CH            : return nChannels;
    case TYPE::VGA: case TYPE::LVDS : return 4;
    case TYPE::GROUP         : return MaxNumberOfGroup;
    default                  : return 0;
  }
}

std::string Digitizer2Gen::WhereText(const Reg & para, int ch_index) const {
  std::string name;
  switch( para.GetType() ){
    case TYPE::CH   : name = "CH";    break;
    case TYPE::VGA  : name = "VGA";   break;
    case TYPE::LVDS : name = "LVDS";  break;
    case TYPE::GROUP: name = "Group"; break;
    default         : return "";      /// a board setting has no index to name
  }
  return name + ":" + (ch_index < 0 ? std::string("All") : std::to_string(ch_index));
}

/// The cached value for a write target. ch_index < 0 is a wildcard: the answer is the shared value,
/// or "(mixed)" when the channels do not agree -- saying "All: 200 -> 300" when only some of them
/// were at 200 would be a fabricated old value.
std::string Digitizer2Gen::MemoryValueText(const Reg & para, int ch_index){
  const int n = ChangeIndexCount(para, nChannels);
  if( n == 0 || ch_index >= 0 ) return GetSettingValueFromMemory(para, ch_index < 0 ? 0 : ch_index);
  const std::string first = GetSettingValueFromMemory(para, 0);
  for( int i = 1; i < n; i++ ){
    if( GetSettingValueFromMemory(para, i) != first ) return "(mixed)";
  }
  return first;
}

/// Every WRITABLE setting memory holds, in a fixed order so two snapshots line up entry by entry.
/// Read-only parameters (temperatures, counters) are left out: they move by themselves and would
/// show up as changes nobody made.
///
/// Since P17 landed the channel half matches master's shape exactly: one chSettingTable for the
/// metadata, chValue[ch][i] for the value. Before it this loop had to reach through 64 copies of
/// the table, which is why the entry order needed care (below).
std::vector<SettingSnap> Digitizer2Gen::SnapshotSettings(){
  std::vector<SettingSnap> snap;
  for( const Reg & r : boardSettings ){
    if( r.ReadWrite() == RW::ReadOnly ) continue;
    snap.push_back({ &r, &r, -1, r.GetValue() });
  }
  for( int i = 0; i < 4; i++ ){
    if( VGASetting[i].ReadWrite() != RW::ReadOnly ) snap.push_back({ &VGASetting[i], &VGASetting[i], i, VGASetting[i].GetValue() });
    for( const Reg & r : LVDSSettings[i] ){
      if( r.ReadWrite() != RW::ReadOnly ) snap.push_back({ &r, &r, i, r.GetValue() });
    }
  }
  for( int i = 0; i < MaxNumberOfGroup; i++ ){
    if( InputDelay[i].ReadWrite() != RW::ReadOnly ) snap.push_back({ &InputDelay[i], &InputDelay[i], i, InputDelay[i].GetValue() });
  }

  /// PARAMETER-major, channel-minor. The merge step below collapses runs of "same parameter, same
  /// old -> new, adjacent indices" into CH:All / CH:1-3,7, and it can ONLY do that if a
  /// parameter's channels sit next to each other in the vector -- it walks forward comparing
  /// `proto` and stops at the first mismatch, so an interleaved order silently produces 64 lines
  /// instead of one while still reporting correct values. Nested this way deliberately, not the
  /// way the arrays read. A green suite does not prove it; the negative control in
  /// check_setting_changelog does.
  ///
  /// One table now (P17), so the parameter and its per-channel value sit in different arrays:
  /// chSettingTable[i] for the metadata, chValue[ch][i] for the value. Same position means the
  /// same parameter, which is what SetChSettingTable() guarantees by sizing both together.
  const int nSet = (int) chSettingTable.size();
  for( int i = 0; i < nSet; i++ ){
    const Reg & proto = chSettingTable[i];
    if( proto.ReadWrite() == RW::ReadOnly ) continue;
    for( int ch = 0; ch < nChannels && ch < MaxNumberOfChannel; ch++ ){
      if( i >= (int) chValue[ch].size() ) continue;
      snap.push_back({ &proto, &proto, ch, chValue[ch][i] });
    }
  }
  return snap;
}

/// Are two CACHED strings the same setting? Both sides here come from settings memory, so there is
/// no Reg-and-answer-type to compare BY the way SameSetting has -- this is the value-vs-value
/// question master's SameSettingValue answers. Reuses this file's existing helpers (sscan,
/// NumEqual, IntEqual, TokensEqual) rather than importing master's parallel implementation, so
/// there is one set of rules for "the board's text means the same number" in the tree.
static bool SameCachedValue(const std::string & a, const std::string & b, double step){
  if( a == b ) return true;
  double x = 0, y = 0;
  if( sscan(a, x) && sscan(b, y) ){
    const double tol = std::max( step > 0 ? 0.5 * step * (1 - 1e-9) : 0.0,
                                 1e-9 + 1e-7 * std::max(std::fabs(x), std::fabs(y)) );
    return std::fabs(x - y) <= tol;
  }
  if( IntEqual(a, b) ) return true;
  return TokensEqual(a, b);
}

void Digitizer2Gen::PushChange(const SettingChange & c){
  if( !changeLogger ) return;
  if( groupDepth > 0 ){
    /// Inside a group: only failures are collected here. The successes will show up in the
    /// before/after comparison at EndChangeGroup, which is what catches the writes that never
    /// reached a WriteValue(Reg) at all (a settings file, ProgramChannels' raw-string path).
    if( !c.ok ) groupFailures.push_back(c);
    return;
  }
  changeLogger(serialNumber, "", { c });
}

void Digitizer2Gen::BeginChangeGroup(const std::string & title){
  if( !changeLogger ) return;
  if( groupDepth++ > 0 ) return;      /// nested: the outer group already covers this span
  groupTitle = title;
  groupBefore = SnapshotSettings();
  groupFailures.clear();
}

void Digitizer2Gen::EndChangeGroup(){
  if( groupDepth == 0 ) return;
  if( --groupDepth > 0 ) return;

  struct Diff { const Reg * reg; const Reg * proto; int index; std::string oldV, newV; };
  std::vector<Diff> diffs;
  const std::vector<SettingSnap> after = SnapshotSettings();

  /// Was settings memory actually POPULATED when the group opened? A Reg's cached value starts as
  /// an empty string and only becomes real when the board is read, so on a board that has never
  /// been read the "before" snapshot is a wall of empty strings -- and a group that reads the
  /// board on its way out (Reset Board, Scope re-program) would then report EVERY writable
  /// setting as " -> 50", ~2700 lines of changes nobody made. In the normal GUI flow the boards
  /// are read at open so this never fires; it is the guard for the flow that does not.
  ///
  /// Judged on a majority, not exactly zero: a parameter that is legitimately always empty (a
  /// write-only register, an unset string) must not by itself look like an uninitialised cache.
  {
    int nBlank = 0;
    for( const SettingSnap & b : groupBefore ) if( b.value.empty() ) nBlank++;
    const bool looksUnread = !groupBefore.empty() && nBlank * 2 > (int) groupBefore.size();
    if( looksUnread ){
      groupBefore.clear();
      /// The failures are still TRUE and still worth reporting -- they came from a write, not from
      /// a comparison. Only the diff is fabricated, so only the diff is dropped. Reported first:
      /// groupFailures is what is being handed over, so it cannot be cleared before this.
      if( changeLogger && !groupFailures.empty() )
        changeLogger(serialNumber, groupTitle, groupFailures);
      groupFailures.clear();
      return;
    }
  }

  /// Position-by-position, so both snapshots must be the same shape. If the tables changed size
  /// under us (a re-open inside a group) the comparison is meaningless and the group reports
  /// nothing but its failures -- better quiet than a fabricated diff.
  if( after.size() == groupBefore.size() ){
    for( size_t i = 0; i < after.size(); i++ ){
      const SettingSnap & b = groupBefore[i];
      const SettingSnap & a = after[i];
      if( a.reg != b.reg || a.proto != b.proto || a.index != b.index ) continue;   /// shape changed after all
      const double step = a.reg->GetAnswers().size() >= 3
                        ? std::fabs(atof(a.reg->GetAnswers()[2].first.c_str())) : 0.0;
      if( SameCachedValue(b.value, a.value, step) ) continue;
      /// A write-only setting holds nothing until it is first written; that is not a change to show.
      if( b.value.empty() && a.reg->ReadWrite() == RW::WriteOnly ) continue;
      diffs.push_back({ a.reg, a.proto, a.index, b.value, a.value });
    }
  }

  /// Merge: the same parameter with the same old -> new on several consecutive indices becomes one
  /// line, "CH:All" or "CH:1-3,7". The snapshot lists a parameter's channels next to each other,
  /// so consecutive-in-vector == consecutive-in-index.
  std::vector<SettingChange> changes;
  for( size_t i = 0; i < diffs.size(); ){
    const Diff & first = diffs[i];
    std::vector<int> idx = { first.index };
    size_t j = i + 1;
    /// proto, not reg. They are the SAME object today (P17 made the table shared), but this field
    /// reads as "the parameter" and reg as "the thing whose value changed". If per-channel
    /// metadata ever returns, keying the merge on reg would silently stop every merge firing.
    while( first.index >= 0 && j < diffs.size() && diffs[j].proto == first.proto
           && diffs[j].oldV == first.oldV && diffs[j].newV == first.newV ){
      idx.push_back(diffs[j].index);
      j++;
    }
    std::string where = WhereText(*first.reg, first.index);
    if( idx.size() > 1 ){
      std::string list;
      if( (int) idx.size() == ChangeIndexCount(*first.reg, nChannels) ){
        list = "All";
      }else{
        for( size_t k = 0; k < idx.size(); ){
          size_t m = k;
          while( m + 1 < idx.size() && idx[m+1] == idx[m] + 1 ) m++;
          if( !list.empty() ) list += ",";
          list += std::to_string(idx[k]) + (m > k ? "-" + std::to_string(idx[m]) : "");
          k = m + 1;
        }
      }
      where = where.substr(0, where.find(':') + 1) + list;
    }
    changes.push_back({ first.reg->GetPara(), where, first.oldV, first.newV, true, "" });
    i = j;
  }
  changes.insert(changes.end(), groupFailures.begin(), groupFailures.end());
  groupBefore.clear();
  groupFailures.clear();

  /// Nothing changed and nothing failed: no delivery at all. master delivers the empty list and
  /// leaves it to the consumer to drop it, which works but costs a cross-thread invokeMethod per
  /// no-op group -- and Start Run / Scope start open a group on EVERY run, so the common case is
  /// the empty one. Dropping it here also makes it impossible for a consumer to print the
  /// "0 setting(s) changed" line that would otherwise be its own bug to guard.
  if( changeLogger && !changes.empty() ) changeLogger(serialNumber, groupTitle, changes);
}

/// A change this object did not perform itself. The broker client's writes go over RPC, so there
/// is no local board write to hook -- the answer arrives as (requested, readback, status) and this
/// is where all three are in hand at once. Same grouping rules as a real write.
void Digitizer2Gen::ReportSettingChange(const Reg & para, int ch_index, const std::string & requested,
                                        const std::string & readback, bool ok, const std::string & why){
  if( !changeLogger ) return;
  const std::string oldValue = MemoryValueText(para, ch_index);
  const std::string newValue = ok ? (readback.empty() ? requested : readback) : requested;
  /// A write that changed nothing is not a change. Judged on the SAME rule as the rest of the
  /// change log (cached-value equality), or a panel re-committing the current value would log.
  if( ok && SameCachedValue(oldValue, newValue,
        para.GetAnswers().size() >= 3 ? std::fabs(atof(para.GetAnswers()[2].first.c_str())) : 0.0) ) return;
  PushChange(SettingChange{ para.GetPara(), WhereText(para, ch_index), oldValue,
                            newValue, ok, ok ? "" : why });
}

/// WriteValue(Reg) with the change log: the old value comes from memory before the write, the new
/// one after (memory then holds what the board took, because WriteValueImpl caches the read-back).
/// Nothing is reported when nothing changed; a failed write is always reported, with the reason.
bool Digitizer2Gen::WriteValue(const Reg para, std::string value, int ch_index){
  if( !changeLogger ) return WriteValueImpl(para, value, ch_index);

  const std::string oldValue = MemoryValueText(para, ch_index);
  const bool ok = WriteValueImpl(para, value, ch_index);
  const std::string newValue = MemoryValueText(para, ch_index);

  const double step = para.GetAnswers().size() >= 3
                    ? std::fabs(atof(para.GetAnswers()[2].first.c_str())) : 0.0;
  if( ok && SameCachedValue(oldValue, newValue, step) ) return ok;

  PushChange(SettingChange{ para.GetPara(), WhereText(para, ch_index), oldValue,
                            ok ? newValue : value, ok, ok ? "" : lastWriteError });
  return ok;
}

/// Write + cache, no change log. Split out of WriteValue(Reg, ...) exactly as master:13455f8 does,
/// and for the same reason: the logging wrapper below needs to see the value the memory held both
/// before and after one write. It is also the entry point a caller uses when it is only POPULATING
/// the cache with a value it did not ask the board to set -- DigiManager in broker mode feeds the
/// RPC read-back in here, so a read does not become a logged change and a broker write is not
/// logged twice.
bool Digitizer2Gen::WriteValueImpl(const Reg para, std::string value, int ch_index){
  lastWriteError.clear();
  const std::string fullPara = para.GetFullPara(ch_index, nChannels);

  /// Clamp ONCE, here, so the write, the read-back check and the cache all use one string.
  /// Clamping inside the path overload instead is what made the clamp invisible: it returned the
  /// clamped value to nobody. master:6b5b8d4 + ab52d29.
  value = ClampToRange(fullPara.c_str(), value);
  if( SendToBoard(fullPara.c_str(), value) || isDummy){
    /// Verify on the board, not on faith: the board can store something other than what we sent.
    /// On a MISMATCH the cache is already correct, because verify() reads through ReadValue(),
    /// which caches the board's answer, and we return false before the SetValue() block below
    /// runs -- so the panels and the per-run SaveSettingsToFile snapshot show the truth. On a
    /// MATCH the cache keeps the clamped string we sent, which is what master does and is right
    /// for a stepped register: DCOffset sent as 50 reads back 50.001, and the setting IS 50.
    /// WriteOnly registers are skipped.
    /// Range paths (/ch/0..63/, /vga/0..3/, ...) are write-only on the board -- reading one
    /// returns "Command error" -- so a write to all of them is verified one index at a time.
    if( !isDummy && para.ReadWrite() != WriteOnly ){
      auto verify = [&](int idx) {
        int st = CAEN_FELib_GenericError;
        std::string back = ReadValue(para, idx, false, &st);
        /// Unreadable is NOT a mismatch. A rejected board (not connected, no such parameter)
        /// must not turn every wildcard write into a reported failure that did not happen --
        /// see BrokerServer.cpp:366, which learned that the hard way.
        if( st != CAEN_FELib_Success ) return true;
        if( SameSetting(para, value, back) ) return true;
        printf("ReadbackMismatch|%d|%-45s| wrote %s, board has %s\n",
               serialNumber, para.GetFullPara(idx, nChannels).c_str(), value.c_str(), back.c_str());
        if( lastWriteError.empty() ) lastWriteError = "board has " + back + " (wrote " + value + ")";
        return false;
      };
      /// How many indices a ch_index of -1 covers for this parameter type.
      int nIndex = 0;
      if( ch_index < 0 ){
        switch( para.GetType() ){
          case TYPE::CH   : nIndex = nChannels; break;
          case TYPE::VGA  : case TYPE::LVDS : nIndex = 4; break;
          case TYPE::GROUP: nIndex = MaxNumberOfGroup; break;
          case TYPE::DIG  : break;
        }
      }
      bool allSame = true;
      if( nIndex > 0 ){
        for( int i = 0; i < nIndex; i++ ) allSame &= verify(i);
      }else{
        allSame = verify(ch_index);
      }
      if( !allSame ) return false;
    }
    int index = FindIndex(para);
    if( index != -1 ){    
      switch(para.GetType()){
        case TYPE::CH :{
          if( ch_index >= 0 ){
            if( ch_index < MaxNumberOfChannel && index < (int) chValue[ch_index].size() )
              chValue[ch_index][index] = value;
          }else{
            for( int ch = 0; ch < nChannels && ch < MaxNumberOfChannel; ch++ ){
              if( index < (int) chValue[ch].size() ) chValue[ch][index] = value;
            }
          }

          //if( ch_index < 0 ) ch_index = 0;
          //printf("%s %s %s |%s|\n", __func__, para.GetPara().c_str(),
          //                     chSettings[ch_index][index].GetFullPara(ch_index).c_str(), 
          //                     chSettings[ch_index][index].GetValue().c_str());
        }break;
        
        case TYPE::VGA : {
          /// Bounded like the CH case above: VGASetting is 4 long and ch_index defaults to -1.
          if( ch_index < 0 || ch_index >= 4 ) break;
          VGASetting[ch_index].SetValue(value);

          //printf("%s %s %s |%s|\n", __func__,  para.GetPara().c_str(),
          //                      VGASetting[ch_index].GetFullPara(ch_index).c_str(), 
          //                      VGASetting[ch_index].GetValue().c_str());
        }break;

        case TYPE::DIG : {
          if( index >= (int) boardSettings.size() ) break;
          boardSettings[index].SetValue(value);
          //printf("%s %s %s |%s|\n", __func__,  para.GetPara().c_str(),
          //                     boardSettings[index].GetFullPara(ch_index).c_str(), 
          //                     boardSettings[index].GetValue().c_str()); 
        }break;
        
        case TYPE::LVDS : {
          if( ch_index < 0 || ch_index >= 4 || index >= (int) LVDSSettings[ch_index].size() ) break;
          LVDSSettings[ch_index][index].SetValue(value);
        }break;

        case TYPE::GROUP : {
          /// InputDelay is MaxNumberOfGroup (16) long, but the panel can hand this a channel
          /// number when a GROUP parameter is edited with the channel picker active.
          if( ch_index < 0 || ch_index >= MaxNumberOfGroup ) break;
          InputDelay[ch_index].SetValue(value);
          // printf("%s %s %s |%s|\n", __func__,  para.GetPara().c_str(),
          //                     InputDelay[ch_index].GetFullPara(ch_index).c_str(), 
          //                     InputDelay[ch_index].GetValue().c_str()); 
        }break;

      }
    }
    return true;
  }else{
    return false;
  }
}

bool Digitizer2Gen::IsSetInRun(const Reg &para) const {
  switch( para.GetType() ){
    case TYPE::CH : {
      const int i = LookUp(chMap, para.GetPara());
      /// setinrun is a property of the PARAMETER, not of the channel. One table now (P17), so
      /// there is no copy to choose from -- this used to read chSettings[0] and justify picking 0.
      return i >= 0 && i < (int) chSettingTable.size() && chSettingTable[i].IsSetInRun();
    }
    case TYPE::DIG : {
      const int i = LookUp(boardMap, para.GetPara());
      return i >= 0 && i < (int) boardSettings.size() && boardSettings[i].IsSetInRun();
    }
    case TYPE::LVDS : {
      const int i = LookUp(LVDSMap, para.GetPara());
      return i >= 0 && i < (int) LVDSSettings[0].size() && LVDSSettings[0][i].IsSetInRun();
    }
    case TYPE::VGA   : return VGASetting[0].IsSetInRun();
    case TYPE::GROUP : return InputDelay[0].IsSetInRun();
  }
  return false;
}

void Digitizer2Gen::ReadSetInRunFlags(){
  if( !isConnected ) return;
  int yes = 0, no = 0, absent = 0;
  auto readFlag = [&](Reg & reg, int index){
    const std::string path = reg.GetFullPara(index, nChannels) + "/setinrun";
    /// CAEN_FELib_GetValue DIRECTLY, deliberately not ReadRaw(): ReadRaw prints "read fail" plus a
    /// full ErrorMsg line on every non-success, and a missing setinrun attribute is EXPECTED -- the
    /// board simply has no such subnode on read-only parameters. Routing this through ReadRaw put
    /// ~114 error lines in the log on every board open and made a normal condition look like a
    /// fault. An expected absence is not an error, so it must not be logged as one; the counts in
    /// the summary line below are the reporting.
    ///
    /// (ReadRaw was also wrong for a second reason: it applies the VX2730 tick scaling to a few
    /// named parameters. Harmless for a boolean attribute, but another reason not to borrow it.)
    char value[32] = {0};
    const int ret = CAEN_FELib_GetValue(handle, path.c_str(), value);
    if( ret != CAEN_FELib_Success ){ absent++; reg.SetSetInRun(false); return; }
    const bool sir = (std::string(value) == "true");
    reg.SetSetInRun(sir);
    if( sir ) yes++; else no++;
  };
  for( auto & reg : boardSettings ) readFlag(reg, -1);
  for( auto & reg : chSettingTable ) readFlag(reg, 0);
  for( int i = 0; i < 4; i++ ){
    readFlag(VGASetting[i], i);
    for( auto & reg : LVDSSettings[i] ) readFlag(reg, i);
  }
  for( int i = 0; i < MaxNumberOfGroup; i++ ) readFlag(InputDelay[i], i);
  printf("Digitizer2Gen::%s | SN %d | setinrun: %d settable in run, %d not, %d with no such "
         "attribute (treated as not settable -- measured correct for the two that have none)\n",
         __func__, serialNumber, yes, no, absent);
}

void Digitizer2Gen::SendCommand(const char * parameter){
  if( !isConnected ) return;
  printf(" %s|%d|Send Command : %s \n", __func__, serialNumber, parameter);
  int ret = CAEN_FELib_SendCommand(handle, parameter);
  if (ret != CAEN_FELib_Success) {
    ErrorMsg(__func__, ret);
    return;
  }
}

void Digitizer2Gen::SendCommand(std::string shortPara){
  std::string haha = "/cmd/" + shortPara;
  SendCommand(haha.c_str());
}

//########################################### Open digitizer
int Digitizer2Gen::OpenDigitizer(const char * url){
  
  //printf("======== %s \n",__func__);

  int ret = CAEN_FELib_Open(url, &handle);

  //printf("===  ret : %d | %d \n", ret, CAEN_FELib_Success);

  if (ret != CAEN_FELib_Success) {
    ErrorMsg(__func__, ret);
    return -1;
  }
  
  isConnected = true;

  printf("#################################################\n");

  //========== PHA and PSD are the same
  serialNumber = atoi(ReadValue(PHA::DIG::SerialNumber).c_str());
  FPGAType = ReadValue(PHA::DIG::FirmwareType);
  isPSD = ( FPGAType == DPPType::PSD );
  isSupportedFw = ( FPGAType == DPPType::PHA || isPSD );
  FPGAVer = atoi(ReadValue(PHA::DIG::FPGA_firmwareVersion).c_str());
  nChannels = atoi(ReadValue(PHA::DIG::NumberOfChannel).c_str());
  ModelName = ReadValue(PHA::DIG::ModelName);
  CupVer = atoi(ReadValue(PHA::DIG::CupVer).c_str());
  int adcRate = atoi(ReadValue(PHA::DIG::ADC_SampleRate).c_str());
  tick2ns = (adcRate > 0) ? 1000/adcRate : 1;
  
  printf("   IP address : %s\n", ReadValue(PHA::DIG::IPAddress).c_str());
  printf("     Net Mask : %s\n", ReadValue(PHA::DIG::NetMask).c_str());
  printf("      Gateway : %s\n", ReadValue(PHA::DIG::Gateway).c_str());
  printf("   Model name : %s\n", ModelName.c_str());
  printf("     DPP Type : %s (%d)\n", FPGAType.c_str(), FPGAVer);
  printf("Serial number : %d\n", serialNumber);
  printf("     ADC bits : %s\n", ReadValue(PHA::DIG::ADC_bit).c_str());
  printf("     ADC rate : %d Msps, tick2ns : %d ns\n", adcRate, tick2ns);
  printf("     Channels : %d\n", nChannels);

  if( FPGAType == DPPType::PHA) {

    printf("========== defining setting arrays for %s \n", FPGAType.c_str());

    boardSettings = PHA::DIG::AllSettings;
    SetChSettingTable(PHA::CH::AllSettings);
    for( int index = 0 ; index < 4; index ++) {
      VGASetting[index] = PHA::VGA::VGAGain;
      LVDSSettings[index] = PHA::LVDS::AllSettings;
    }
    for( int idx = 0; idx < 16; idx ++ ){
      InputDelay[idx] = PHA::GROUP::InputDelay;
    }

    //build map
    for( int i = 0; i < (int) PHA::DIG::AllSettings.size(); i++) boardMap[PHA::DIG::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PHA::LVDS::AllSettings.size(); i++) LVDSMap[PHA::LVDS::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PHA::CH::AllSettings.size(); i++) chMap[PHA::CH::AllSettings[i].GetPara()] = i;

  }else if (FPGAType == DPPType::PSD){

    printf("========== defining setting arrays for %s \n", FPGAType.c_str());

    boardSettings = PSD::DIG::AllSettings;
    SetChSettingTable(PSD::CH::AllSettings);
    for( int index = 0 ; index < 4; index ++) {
      VGASetting[index] = PSD::VGA::VGAGain;
      LVDSSettings[index] = PSD::LVDS::AllSettings;
    }
    for( int idx = 0; idx < 16; idx ++ ){
      InputDelay[idx] = PSD::GROUP::InputDelay;
    }

    //build map
    for( int i = 0; i < (int) PSD::DIG::AllSettings.size(); i++) boardMap[PSD::DIG::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PSD::LVDS::AllSettings.size(); i++) LVDSMap[PSD::LVDS::AllSettings[i].GetPara()] = i;
    for( int i = 0; i < (int) PSD::CH::AllSettings.size(); i++) chMap[PSD::CH::AllSettings[i].GetPara()] = i;

  }else{
    printf(" DPP Type %s is not supported.\n", FPGAType.c_str());
    /// A firmware this software cannot decode must never count as connected (audit #12):
    /// close now so IsConnected() is false and the caller treats it as a dummy. The flag is
    /// forced even if CAEN_FELib_Close failed -- an unsupported board listed as a real one
    /// is the bug; the leaked handle at worst costs one session, the destructor skips it.
    /// isConnected is already true at this point (set above, before this branch), so the call
    /// really does close. Ported from master:e7630b2 #12, 2026-11-06.
    CloseDigitizer();
    isConnected = false;
    return -303;
  }

  AdjustParameterRanges();
  ReadAllSettings();
  /// Once per open, not per write: setinrun is static device-tree metadata.
  ReadSetInRunFlags();
  //------ set default setting file name
  settingFileName = "settings_"+ std::to_string(serialNumber) + ".dat";

  printf("====================== \n");

  return 0;
}

int Digitizer2Gen::CloseDigitizer(){
  printf("========Digitizer2Gen::%s \n",__func__);
  if( isConnected == true ){
    int ret = CAEN_FELib_Close(handle);
    if (ret != CAEN_FELib_Success) {
      ErrorMsg(__func__, ret);
      return 0;
    }
    isConnected = false;
  }
  return 0;
}

/// The ONE channel-parameter table, plus every channel's value slot. P17, master:a744906.
///
/// Assigning the table and sizing chValue[] are one operation deliberately: the two are indexed by
/// the same position, so a table that is longer than a channel's value row silently re-pairs a
/// parameter with another channel's value. All MaxNumberOfChannel rows are sized, not just
/// nChannels -- the old code assigned only the first nChannels copies, which is exactly how
/// channels nChannels..63 ended up holding compile-time answers the board never gave.
void Digitizer2Gen::SetChSettingTable(const std::vector<Reg> & table){
  chSettingTable = table;
  for( int ch = 0; ch < MaxNumberOfChannel; ch++ )
    chValue[ch].assign(chSettingTable.size(), "");
}

//########################################### Adjust parameter ranges for model/firmware
void Digitizer2Gen::AdjustParameterRanges(){

  printf("Digitizer2Gen::%s | Model=%s, FPGA=%s\n", __func__, ModelName.c_str(), FPGAType.c_str());

  // Helper to update a channel parameter's answers (min/max/step for INTEGER, or value list for COMBOX)
  auto updateChParam = [&](const std::string & paraName, std::vector<std::pair<std::string,std::string>> newAnswers){
    if( chMap.find(paraName) == chMap.end() ) return;
    int idx = chMap[paraName];
    /// ONE write, not one per channel. This loop used to run ch < nChannels over 64 separate
    /// copies, so the copies past nChannels kept the compile-time min/max/step: a range the board
    /// never gave them, and the reason P17 exists. With one table the question cannot be asked.
    if( idx >= 0 && idx < (int) chSettingTable.size() )
      chSettingTable[idx].SetAnswers(newAnswers);
  };

  //========== VX2730 adjustments
  // VX2730 has 500 Msps (2ns tick), but time parameters use an internal 4x scaling:
  //   ReadValue multiplies firmware value by 4 to return ns
  //   WriteValue divides user ns by 4 before sending to firmware
  // So user-facing range = firmware internal range × 4
  if( ModelName == "VX2730" ){
    // firmware internal: min=32, step=8 → user: min=128, step=32
    updateChParam("ChRecordLengthT", {{"128",""},{"16200",""},{"32",""}});
    updateChParam("ChPreTriggerT",   {{"128",""},{"8000",""},{"32",""}});

    // PSD-specific time params
    if( FPGAType == DPPType::PSD ){
      // firmware internal: min=2, step=2 → user: min=8, step=8
      updateChParam("CFDDelayT",          {{"8",""},{"2040",""},{"8",""}});
      updateChParam("GateLongLengthT",    {{"8",""},{"8000",""},{"8",""}});
      updateChParam("GateShortLengthT",   {{"8",""},{"8000",""},{"8",""}});
      // firmware internal: min=16, step=2 → user: min=64, step=8
      updateChParam("GateOffsetT",        {{"64",""},{"2000",""},{"8",""}});
      updateChParam("AbsoluteBaseline",   {{"0",""},{"16383",""},{"1",""}});
      updateChParam("SignalOffset",       {{"-1000000",""},{"1000000",""},{"50",""}});
    }

    // WaveDataSource: VX2730 doesn't support ADC_TEST_* values
    updateChParam("WaveDataSource", {{"ADC_DATA","Input ADC"},
                                     {"Ramp","Ramp generator"},
                                     {"IPE","Internal Pulse Emulator"},
                                     {"SquareWave","Test Pulse (Square Wave)"}});

    // AntiCoincidenceMask: VX2730 firmware has issues with ITLA/ITLB
    /// {"TRGIN",...} not {"TrgIn",...}: the board's canonical value for the CHANNEL-level
    /// mask params is TRGIN (device tree), same reason as core/DigiParameters.h.
    updateChParam("AntiCoincidenceMask", {{"Disabled","Disabled"},
                                          {"Ch64Trigger","Channel 64-Trigger"},
                                          {"TRGIN","TRG-IN"},
                                          {"GlobalTriggerSource","Global Trigger Source"}});
  }

  //========== PSD firmware adjustments (both VX2730 and VX2745)
  if( FPGAType == DPPType::PSD ){
    // ChPreTriggerT: PSD max is 8000 (PHA max is 32000)
    if( ModelName != "VX2730" ){ // VX2730 already set above
      updateChParam("ChPreTriggerT", {{"32",""},{"8000",""},{"8",""}});
    }
  }
}

//########################################### DAQ
Digitizer2Gen::StatEvents Digitizer2Gen::EnsureStatEvents(){
  /// A dummy has no board to answer, and reporting Failed for one would be a lie about a thing
  /// that cannot go wrong.
  if( isDummy || !isConnected ) return StatEvents::On;

  if( ReadValue(PHA::DIG::EnableStatisticEvents) == "True" ) return StatEvents::On;

  /// EnStatEvents is setinrun=false (measured on VX2745 SN 32575: /par/EnStatEvents/setinrun
  /// reads "false"), so a running board refuses it. Refusing here rather than poking the board
  /// with a write that cannot land is master:3168f7c's point -- but note this is acqON, OUR flag,
  /// not the board's per-parameter setinrun table (that is P34, still open). It is enough for
  /// this one call site and it does not pretend to be more.
  if( acqON.load(std::memory_order_relaxed) ) return StatEvents::BlockedByRun;

  return WriteValue(PHA::DIG::EnableStatisticEvents, "True") ? StatEvents::TurnedOn
                                                             : StatEvents::Failed;
}

void Digitizer2Gen::StartACQ(){

  /// Before arming: the parameter cannot change while acquiring, and arming is the first thing
  /// that makes it "while acquiring". Both modes funnel through here (BrokerServer.cpp:488,
  /// DigiManager.cpp:304), so this is the one place that covers both.
  switch( EnsureStatEvents() ){
    case StatEvents::TurnedOn:
      printf("Digitizer2Gen::%s | SN %d | EnStatEvents was off; turned on (board statistics "
             "read zero without it)\n", __func__, serialNumber);
      break;
    case StatEvents::BlockedByRun:
      printf("Digitizer2Gen::%s | SN %d | WARNING: EnStatEvents is OFF and cannot be set while "
             "acquiring -- statistics will read zero\n", __func__, serialNumber);
      break;
    case StatEvents::Failed:
      printf("Digitizer2Gen::%s | SN %d | WARNING: failed to set EnStatEvents -- statistics "
             "will read zero\n", __func__, serialNumber);
      break;
    case StatEvents::On: break;   // the normal case; silent on purpose
  }

  SendCommand("/cmd/armacquisition"); // this will also clear data
  SendCommand("/cmd/swstartacquisition");

  /// Kept, but OpenOutFile() (which MainWindow calls BEFORE this) is the authoritative reset for a
  /// saving run: it must open index 0 even when the previous run ended mid-rollover. These lines
  /// still matter for no-save runs, which never open a file and would otherwise show the previous
  /// run's total in the file-size label.
  outFileIndex = 0;
  outFileSize = 0;
  FinishedOutFilesSize = 0;

  acqON = true;
}

void Digitizer2Gen::StopACQ(){
  
  SendCommand("/cmd/SwStopAcquisition");
  SendCommand("/cmd/disarmacquisition");
  
  acqON = false;
}

void Digitizer2Gen::SetDataFormat(unsigned short dataFormat){
  
  printf("%s : %d for digi-%d %s\n", __func__, dataFormat, serialNumber, FPGAType.c_str() );

  /// initialised, because the dataFormat if-ladder below is not exhaustive
  int ret = CAEN_FELib_Success;

  ///========== get endpoint and endpoint folder handle
  if( dataFormat == DataFormat::Raw ){

    ret  = CAEN_FELib_GetHandle(handle, "/endpoint/raw", &ep_handle);
    ret |= CAEN_FELib_GetParentHandle(ep_handle, NULL, &ep_folder_handle);
    ret |= CAEN_FELib_SetValue(ep_folder_handle, "/par/activeendpoint", "raw");

    if (ret != CAEN_FELib_Success) {
      ErrorMsg("Set active endpoint", ret);
      return;
    }

  }else{

    if( FPGAType == DPPType::PHA ){
      ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppha", &ep_handle);
      ret |= CAEN_FELib_GetParentHandle(ep_handle, NULL, &ep_folder_handle);
      ret |= CAEN_FELib_SetValue(ep_folder_handle, "/par/activeendpoint", "dpppha");
    }else if(FPGAType == DPPType::PSD) {
      ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppsd", &ep_handle);
      ret |= CAEN_FELib_GetParentHandle(ep_handle, NULL, &ep_folder_handle);
      ret |= CAEN_FELib_SetValue(ep_folder_handle, "/par/activeendpoint", "dpppsd");
    }else{
      ErrorMsg("DPP-Type not supported.", CAEN_FELib_GenericError);
      return;
    }

    if (ret != CAEN_FELib_Success) {
      ErrorMsg("Set active endpoint", ret);
      return;
    }
  }



  if( hit ) delete hit;
  hit = new Hit();
  hit->SetDataType(dataFormat, FPGAType);
  dataStartIdentifier = 0xAA00 + dataFormat;
  if(FPGAType == DPPType::PSD ) dataStartIdentifier += 0x0010;

  //^===================================================== PSD
  if( FPGAType == DPPType::PHA) {
    if( dataFormat == DataFormat::ALL ){  
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",              \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",            \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",       \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",               \"type\" : \"U16\" }, \
        { \"name\" : \"ANALOG_PROBE_1\",       \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_2\",       \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_1\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_2\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_3\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_4\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_1_TYPE\",  \"type\" : \"U8\" }, \
        { \"name\" : \"ANALOG_PROBE_2_TYPE\",  \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_1_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_2_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_3_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_4_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"WAVEFORM_SIZE\",        \"type\" : \"SIZE_T\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",   \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\",  \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",          \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",      \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",           \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",                \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",    \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",           \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::OneTrace ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",      \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"ANALOG_PROBE_1\",      \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_1_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"WAVEFORM_SIZE\",       \"type\" : \"SIZE_T\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",  \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\", \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",         \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",     \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",          \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",               \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",   \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",          \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::NoTrace ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",      \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",  \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\", \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",         \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",     \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",          \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",               \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",   \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",          \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::Minimum ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",   \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\", \"type\" : \"U64\" }, \
        { \"name\" : \"ENERGY\",    \"type\" : \"U16\" } \
      ]");
    }

    if( dataFormat == DataFormat::MiniWithFineTime ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",           \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",         \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",    \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",            \"type\" : \"U16\" } \
      ]");
    }

  //^===================================================== PSD
  }else if ( FPGAType == DPPType::PSD ){

    if( dataFormat == DataFormat::ALL ){  
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",              \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",            \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",       \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",               \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY_SHORT\",         \"type\" : \"U16\" }, \
        { \"name\" : \"ANALOG_PROBE_1\",       \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_2\",       \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_1\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_2\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_3\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"DIGITAL_PROBE_4\",      \"type\" : \"U8\",  \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_1_TYPE\",  \"type\" : \"U8\" }, \
        { \"name\" : \"ANALOG_PROBE_2_TYPE\",  \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_1_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_2_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_3_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"DIGITAL_PROBE_4_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"WAVEFORM_SIZE\",        \"type\" : \"SIZE_T\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",   \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\",  \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",          \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",      \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",           \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",                \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",    \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",           \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::OneTrace ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",      \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY_SHORT\",        \"type\" : \"U16\" }, \
        { \"name\" : \"ANALOG_PROBE_1\",      \"type\" : \"I32\", \"dim\" : 1 }, \
        { \"name\" : \"ANALOG_PROBE_1_TYPE\", \"type\" : \"U8\" }, \
        { \"name\" : \"WAVEFORM_SIZE\",       \"type\" : \"SIZE_T\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",  \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\", \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",         \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",     \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",          \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",               \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",   \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",          \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::NoTrace ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",      \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY_SHORT\",        \"type\" : \"U16\" }, \
        { \"name\" : \"FLAGS_LOW_PRIORITY\",  \"type\" : \"U16\"}, \
        { \"name\" : \"FLAGS_HIGH_PRIORITY\", \"type\" : \"U16\" }, \
        { \"name\" : \"TRIGGER_THR\",         \"type\" : \"U16\" }, \
        { \"name\" : \"TIME_RESOLUTION\",     \"type\" : \"U8\" }, \
        { \"name\" : \"BOARD_FAIL\",          \"type\" : \"BOOL\" }, \
        { \"name\" : \"FLUSH\",               \"type\" : \"BOOL\" }, \
        { \"name\" : \"AGGREGATE_COUNTER\",   \"type\" : \"U32\" }, \
        { \"name\" : \"EVENT_SIZE\",          \"type\" : \"SIZE_T\" } \
      ]");
    }

    if( dataFormat == DataFormat::MiniWithFineTime ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"FINE_TIMESTAMP\",      \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY_SHORT\",        \"type\" : \"U16\" } \
      ]");
    }

    if( dataFormat == DataFormat::Minimum ){
      ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      "[ \
        { \"name\" : \"CHANNEL\",             \"type\" : \"U8\" }, \
        { \"name\" : \"TIMESTAMP\",           \"type\" : \"U64\" }, \
        { \"name\" : \"ENERGY\",              \"type\" : \"U16\" }, \
        { \"name\" : \"ENERGY_SHORT\",        \"type\" : \"U16\" } \
      ]");
    }

  }

  if( dataFormat == DataFormat::Raw ){
    ret = CAEN_FELib_SetReadDataFormat(ep_handle, 
      " [ \
         { \"name\": \"DATA\",     \"type\": \"U8\", \"dim\": 1 }, \
         { \"name\": \"SIZE\",     \"type\": \"SIZE_T\" }, \
         { \"name\": \"N_EVENTS\", \"type\": \"U32\" } \
      ]"
    );
  }

  if (ret != CAEN_FELib_Success) {
    ErrorMsg("Set Read Data Format", ret);
    return;
  }

  //TODO Statistic handle and endpoint
  if( FPGAType == DPPType::PHA ) ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppha/stats", &stat_handle);
  if( FPGAType == DPPType::PSD ) ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppsd/stats", &stat_handle);
  ret |= CAEN_FELib_SetReadDataFormat(stat_handle, 
    " [ \
        { \"name\": \"REAL_TIME_NS\",    \"type\": \"U64\", \"dim\": 1 }, \
        { \"name\": \"DEAD_TIME_NS\",    \"type\": \"U64\", \"dim\": 1 }, \
        { \"name\": \"LIVE_TIME_NS\",    \"type\": \"U64\", \"dim\": 1 }, \
        { \"name\": \"TRIGGER_CNT\",     \"type\": \"U32\", \"dim\": 1 }, \
        { \"name\": \"SAVED_EVENT_CNT\", \"type\": \"U32\", \"dim\": 1 } \
    ]"
  );

  if (ret != CAEN_FELib_Success) {
    ErrorMsg("Set Statistics", ret);
    return;
  }

}

int Digitizer2Gen::ReadStat(){

  /// Under Raw, ReadData() on the DAQ thread already fills realTime/deadTime/liveTime/
  /// triggerCount/savedEventCount from the decoder's time-counter events. Reading the stats
  /// endpoint here, from the GUI timer thread, would write the same five arrays concurrently --
  /// and the decoder's numbers are the authoritative ones on that path anyway.
  if( hit && hit->dataType == DataFormat::Raw ) return CAEN_FELib_Success;

  /// stat_handle is only created by SetDataFormat() at start-run (scope start too). The scalar
  /// timer runs whenever the panel is visible, so before the first run -- or after the digitizers
  /// are closed and the CAEN_FELib handles are gone -- it would ReadData on an uninitialized or
  /// stale handle and spam "-9: not a valid handle ... closed connection" every tick.
  if( !isConnected || stat_handle == 0 ) return CAEN_FELib_Success;

  int ret = CAEN_FELib_ReadData(stat_handle, 100,
        realTime,
        deadTime,
        liveTime,
        triggerCount,
        savedEventCount
      );

  if (ret != CAEN_FELib_Success) ErrorMsg("Read Statistics", ret);

  for( int ch = 0; ch < nChannels; ch++) ReadValue( PHA::CH::SelfTrgRate, ch);

  return ret; // the status of the stat read; the ReadValue calls above no longer clobber it
}

void Digitizer2Gen::PrintStat(){
  printf("ch | Real Time[ns] | Dead Time[ns] | Live Time[ns] | Trigger |  Saved  | Rate[Hz] | Self Trig Rate [Hz] \n");
  for( int i = 0; i < nChannels; i++){
    //if( triggerCount[i] == 0 ) continue;
    if( atoi(GetChValue(i, 0).c_str()) == 0 ) continue;
    printf("%02d | %13lu | %13lu | %13lu | %7u | %7u | %8.3f | %d\n", 
         i, realTime[i], deadTime[i], liveTime[i], triggerCount[i], savedEventCount[i], triggerCount[i]*1e9*1.0/realTime[i], atoi(GetChValue(i, 0).c_str()));
  }
}

int Digitizer2Gen::ReadData(){
  //printf("Digitizer2Gen::%s, DPP : %s, dataFormat : %d \n", __func__, FPGAType.c_str(), hit->dataType);

  /// Above the FPGAType guard, because that guard does NOT stop a dummy: SetDummy() sets
  /// FPGAType to DPP_PHA, so a dummy falls straight through to hit->dataType below — and hit is
  /// null for a dummy, since only SetDataFormat() allocates it and that returns early when the
  /// CAEN handle is 0. Stop rather than Timeout: ReadDataThread::run() has no sleep of its own,
  /// so every other code loops straight back in and spins a core.
  /// per call, not latched, and ABOVE the early return: a call that bails out must not leave the
  /// previous blob's value set, or a read loop polling StopRunSeen() ends the run twice.
  stopRunSeen = false;
  if( isDummy || hit == NULL ) return CAEN_FELib_Stop;

  if( !isSupportedFw ) return -404;

  /// local, not a member: the GUI thread calls ReadValue() on this same object while we are here,
  /// and a shared member would let it overwrite our status between the read and the check below.
  int ret = CAEN_FELib_GenericError;

  if( hit->dataType == DataFormat::ALL ){
    if( !isPSD ){
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        hit->analog_probes[0],
        hit->analog_probes[1],
        hit->digital_probes[0],
        hit->digital_probes[1],
        hit->digital_probes[2],
        hit->digital_probes[3],
        &hit->analog_probes_type[0],
        &hit->analog_probes_type[1],
        &hit->digital_probes_type[0],
        &hit->digital_probes_type[1],
        &hit->digital_probes_type[2],
        &hit->digital_probes_type[3],
        &hit->traceLenght,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );

      //printf("ch:%02d, trace Length %ld \n", hit->channel, hit->traceLenght);
    }else{
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        &hit->energy_short,
        hit->analog_probes[0],
        hit->analog_probes[1],
        hit->digital_probes[0],
        hit->digital_probes[1],
        hit->digital_probes[2],
        hit->digital_probes[3],
        &hit->analog_probes_type[0],
        &hit->analog_probes_type[1],
        &hit->digital_probes_type[0],
        &hit->digital_probes_type[1],
        &hit->digital_probes_type[2],
        &hit->digital_probes_type[3],
        &hit->traceLenght,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );

      //printf("ch:%02d, energy: %d, trace Length %ld \n", hit->channel, hit->energy, hit->traceLenght);

    }

    hit->isTraceAllZero = false;

  }else if( hit->dataType == DataFormat::OneTrace){
    if( !isPSD ){
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        hit->analog_probes[0],
        &hit->analog_probes_type[0],
        &hit->traceLenght,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );
    }else{
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        &hit->energy_short,
        hit->analog_probes[0],
        &hit->analog_probes_type[0],
        &hit->traceLenght,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );
    }

    hit->isTraceAllZero = false;

  }else if( hit->dataType == DataFormat::NoTrace){
    if( !isPSD ){
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );
    }else{
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        &hit->energy_short,
        &hit->flags_low_priority,
        &hit->flags_high_priority,
        &hit->trigger_threashold,
        &hit->downSampling,
        &hit->board_fail,
        &hit->flush,
        &hit->aggCounter,
        &hit->event_size
      );
    }

    hit->isTraceAllZero = true;

  }else if( hit->dataType == DataFormat::MiniWithFineTime){
    if( !isPSD ){
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy
      );
    }else{
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->fine_timestamp,
        &hit->energy,
        &hit->energy_short
      );
    }

    hit->isTraceAllZero = true;

  }else if( hit->dataType == DataFormat::Minimum){
    if( !isPSD ){
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->energy
      );
    }else{
      ret = CAEN_FELib_ReadData(ep_handle, 100,
        &hit->channel,
        &hit->timestamp,
        &hit->energy,
        &hit->energy_short
      );
    }

    hit->isTraceAllZero = true;

  }else if( hit->dataType == DataFormat::Raw){

    ret = CAEN_FELib_ReadData(ep_handle, 100, hit->data, &hit->dataSize, &hit->n_events);

    if( ret == CAEN_FELib_Success && hit->dataSize > 0 ){
      rawDecoder.LoadBlob(hit->data, hit->dataSize, isPSD);
      stopRunSeen = rawDecoder.SawStopRun();

      // Decode all hits and push to ring buffers (waveform samples are skipped). Read in place:
      // Hits() is a const reference into the decoder, valid until the next LoadBlob(), so there is
      // no per-hit copy the way the old Next(DecodedHit&) made one.
      for( const RawDecoder::DecodedHit & decoded : rawDecoder.Hits() ){
        if( decoded.channel < nChannels ){
          ringBuffer[decoded.channel].push({decoded.energy, decoded.energy_short});
          /// Both timestamps are raw here (RawDecoder.h:18-19), so apply the same scaling the DPP
          /// path below applies in place: timestamp -> ns, fine_timestamp -> units of 1/1024 ns.
          /// Only filled when something is actually analysing; see fillHitRing.
          if( fillHitRing.load(std::memory_order_relaxed) ){
            hitRing.push({ decoded.timestamp * tick2ns,
                           decoded.energy, decoded.energy_short,
                           (uint16_t)(decoded.fine_timestamp * tick2ns),
                           decoded.channel,
                           (uint8_t)(decoded.flags_high_priority & 0xFF) });
          }
        }
      }

      // Apply stat updates from time/counter events
      for( const auto& su : rawDecoder.GetStatUpdates() ){
        if( su.channel < nChannels ){
          realTime[su.channel]       = su.realTime;
          deadTime[su.channel]       = su.deadTime;
          liveTime[su.channel]       = (su.realTime > su.deadTime) ? (su.realTime - su.deadTime) : 0;
          triggerCount[su.channel]   = su.triggerCount;
          savedEventCount[su.channel] = su.savedEventCount;
        }
      }
    }

    hit->isTraceAllZero = true; // hit struct itself has no trace, traces go directly to traceRingBuffer

  }else{
    return CAEN_FELib_UNKNOWN;
  }

  if( ret != CAEN_FELib_Success) {
    //ErrorMsg("ReadData()");
    return ret;
  }

  //======== fill the ring buffers for the histograms and the event builder
  /// Done BEFORE the in-place scaling below, so both fields are scaled explicitly here and the
  /// raw-decode path above can apply exactly the same scaling to its own raw values.
  /// The channel guard also covers the histogram ring, which was missing one (the raw path has it).
  if( hit->dataType != DataFormat::Raw && hit->channel < nChannels ){
    ringBuffer[hit->channel].push({hit->energy, hit->energy_short});
    /// Only filled when something is actually analysing; see fillHitRing.
    if( fillHitRing.load(std::memory_order_relaxed) ){
      hitRing.push({ hit->timestamp * tick2ns,
                     hit->energy, hit->energy_short,
                     (uint16_t)(hit->fine_timestamp * tick2ns),
                     hit->channel,
                     (uint8_t)(hit->flags_high_priority & 0xFF) });
    }
  }

  hit->timestamp     *= tick2ns;

  /// Both fields are meant to carry physical time: timestamp in ns, fine_timestamp in ps.
  /// timestamp is exact. fine_timestamp is within 2.4%: the raw field is a 10-bit fraction of one
  /// tick, so a true picosecond value is raw * tick2ns * 1000/1024 (= 7.8125 ps per LSB at
  /// tick2ns 8, per format_RAW.md:308), while this scales by tick2ns alone and so reads 1024/1000
  /// high. Combining coarse + fine as ts + fine/1000 therefore overshoots the tick boundary by
  /// ~190 ps at the top of the fine range, which shows up as a sawtooth in timing spectra.
  /// Not changed here because the same convention is in Aux/EventBuilderRaw.cpp:137 and is already
  /// baked into every .sol file; correcting it means changing all of them together.
  hit->fine_timestamp *= tick2ns;

  //======== fill trace ring buffer for scope
  if( !hit->isTraceAllZero ){
    TraceSnapshot& ts = traceRingBuffer.nextSlot();
    ts.traceLenght = hit->traceLenght;
    memcpy(ts.analog_probes[0], hit->analog_probes[0], hit->traceLenght * sizeof(int32_t));
    memcpy(ts.analog_probes[1], hit->analog_probes[1], hit->traceLenght * sizeof(int32_t));
    memcpy(ts.digital_probes[0], hit->digital_probes[0], hit->traceLenght);
    memcpy(ts.digital_probes[1], hit->digital_probes[1], hit->traceLenght);
    memcpy(ts.digital_probes[2], hit->digital_probes[2], hit->traceLenght);
    memcpy(ts.digital_probes[3], hit->digital_probes[3], hit->traceLenght);
    traceRingBuffer.advance();
  }

  return ret;
}

//###########################################

void Digitizer2Gen::OpenOutFile(std::string fileName, const char * mode){
  /// A new file series always starts at index 0. This must happen HERE, not in StartACQ():
  /// MainWindow calls OpenOutFile() before Digitizer2Gen::StartACQ(), so a reset that lives only
  /// there keeps the previous run's rollover index -- run N's first file would be named after
  /// run N-1's last file, and run N's own later rollover would then reopen that same name with
  /// "wb" and silently truncate the run's first 2 GB.
  outFileIndex = 0;
  FinishedOutFilesSize = 0;
  fileWriteError = false;
  droppedHitCount = 0;
  outFileNameBase = fileName;
  const char * ext = (hit && hit->dataType == DataFormat::Raw) ? "sol_raw" : "sol";
  snprintf(outFileName, sizeof(outFileName), "%s_%03d.%s", fileName.c_str(), outFileIndex, ext);
  /// Default stdio buffering on purpose: no setvbuf() to a large buffer, here or after the rollover
  /// fopen. A big buffer saves CPU in the read thread but holds up to its size of data in memory, so
  /// a crash or kill loses it, and at low rates it reaches disk minutes late. The DAQ puts not losing
  /// data first, and readout is limited by the network link, not by this thread's CPU.
  outFile = fopen(outFileName, mode);
  if( outFile == NULL ){
    /// Set the error flag like the write/rollover failures do: without it SaveDataToFile()
    /// drops every hit with droppedHitCount stuck at 0 and ReadDataThread's DAQ-log warning
    /// never fires -- a save run that records nothing would look like "ACQ On" on the GUI.
    /// Ported from master:9cbd0ae audit #3, 2026-11-06.
    fileWriteError = true;
    printf("Digitizer2Gen::%s | failed to open file '%s'\n", __func__, outFileName);
    outFileSize = 0;
    return;
  }
  fseek(outFile, 0L, SEEK_END);
  outFileSize = ftell(outFile);

}

/// Idempotent: outFile is nulled, so a second call does nothing. Two paths reach here -- the
/// end-of-run loop in MainWindow::StopACQ() and MainWindow::CloseDigitizers() -- and without the
/// null, the second fclose() would be on an already-closed FILE*, and SaveDataToFile()'s
/// "if( outFile == NULL ) return" guard would be looking at a dangling pointer.
void Digitizer2Gen::CloseOutFile(){
  if( outFile != NULL ) {
    fclose(outFile);
    outFile = NULL;
    int result = chmod(outFileName, S_IRUSR | S_IRGRP | S_IROTH);
    if( result != 0 ) printf("somewrong when set file (%s) to read only.", outFileName);
  }
}

void Digitizer2Gen::SaveDataToFile(){

  if( outFile == NULL ){
    /// The error branch below (or the rollover open) closed the file; every hit from here on is
    /// lost. Count them so ReadDataThread can report the damage in the DAQ log.
    if( fileWriteError ) droppedHitCount ++;
    return;
  }

  /// No cast needed now that outFileSize is 64-bit; the old `(unsigned long)` cast was only
  /// there to widen a 32-bit counter, and it hid the fact that the counter could not reach
  /// the cap. Comparison is unsigned either way, so an ftell error (-1 -> huge) still trips
  /// the rollover exactly as before (measured, see tests/check_file_size64.cpp).
  if( outFileSize > MaxOutFileSize ){
    FinishedOutFilesSize += ftell(outFile);
    CloseOutFile();
    outFileIndex ++;
    const char * ext = (hit && hit->dataType == DataFormat::Raw) ? "sol_raw" : "sol";
    snprintf(outFileName, sizeof(outFileName), "%s_%03d.%s", outFileNameBase.c_str(), outFileIndex, ext);
    outFile = fopen(outFileName, "wb"); //overwrite binary
    if( outFile == NULL ){
      fileWriteError = true;  /// this hit is lost too
      droppedHitCount ++;
      printf("Digitizer2Gen::%s | failed to open new file '%s'\n", __func__, outFileName);
      return;
    }
  }

  if( hit->dataType == DataFormat::ALL){
    fwrite(&dataStartIdentifier,      2, 1, outFile);
    fwrite(&hit->channel,             1, 1, outFile);
    fwrite(&hit->energy,              2, 1, outFile);
    if( isPSD ) fwrite(&hit->energy_short, 2, 1, outFile);
    fwrite(&hit->timestamp,           6, 1, outFile);
    fwrite(&hit->fine_timestamp,      2, 1, outFile);
    fwrite(&hit->flags_high_priority, 1, 1, outFile);
    fwrite(&hit->flags_low_priority,  2, 1, outFile);
    fwrite(&hit->downSampling,        1, 1, outFile);
    fwrite(&hit->board_fail,          1, 1, outFile);
    fwrite(&hit->flush,               1, 1, outFile);
    fwrite(&hit->trigger_threashold,  2, 1, outFile);
    fwrite(&hit->event_size,          8, 1, outFile);
    fwrite(&hit->aggCounter,          4, 1, outFile);
    fwrite(&hit->traceLenght,         8, 1, outFile);
    fwrite(hit->analog_probes_type,   2, 1, outFile);
    fwrite(hit->digital_probes_type,  4, 1, outFile);
    fwrite(hit->analog_probes[0], hit->traceLenght*4, 1, outFile);
    fwrite(hit->analog_probes[1], hit->traceLenght*4, 1, outFile);
    fwrite(hit->digital_probes[0], hit->traceLenght, 1, outFile);
    fwrite(hit->digital_probes[1], hit->traceLenght, 1, outFile);
    fwrite(hit->digital_probes[2], hit->traceLenght, 1, outFile);
    fwrite(hit->digital_probes[3], hit->traceLenght, 1, outFile);

  }else if( hit->dataType == DataFormat::OneTrace){
    fwrite(&dataStartIdentifier,        2, 1, outFile);
    fwrite(&hit->channel,               1, 1, outFile);
    fwrite(&hit->energy,                2, 1, outFile);
    if( isPSD ) fwrite(&hit->energy_short, 2, 1, outFile);
    fwrite(&hit->timestamp,             6, 1, outFile);
    fwrite(&hit->fine_timestamp,        2, 1, outFile);
    fwrite(&hit->flags_high_priority,   1, 1, outFile);
    fwrite(&hit->flags_low_priority,    2, 1, outFile);
    fwrite(&hit->traceLenght,           8, 1, outFile);
    fwrite(&hit->analog_probes_type[0], 1, 1, outFile);
    fwrite(hit->analog_probes[0], hit->traceLenght*4, 1, outFile);

  }else if( hit->dataType == DataFormat::NoTrace ){
    fwrite(&dataStartIdentifier,      2, 1, outFile);
    fwrite(&hit->channel,             1, 1, outFile);
    fwrite(&hit->energy,              2, 1, outFile);
    if( isPSD ) fwrite(&hit->energy_short, 2, 1, outFile);
    fwrite(&hit->timestamp,           6, 1, outFile);
    fwrite(&hit->fine_timestamp,      2, 1, outFile);
    fwrite(&hit->flags_high_priority, 1, 1, outFile);
    fwrite(&hit->flags_low_priority,  2, 1, outFile);

  }else if( hit->dataType == DataFormat::MiniWithFineTime ){
    fwrite(&dataStartIdentifier, 2, 1, outFile);
    fwrite(&hit->channel,        1, 1, outFile);
    fwrite(&hit->energy,         2, 1, outFile);
    if( isPSD ) fwrite(&hit->energy_short, 2, 1, outFile);
    fwrite(&hit->timestamp,      6, 1, outFile);
    fwrite(&hit->fine_timestamp, 2, 1, outFile);

  }else if( hit->dataType == DataFormat::Minimum ){
    fwrite(&dataStartIdentifier, 2, 1, outFile);
    fwrite(&hit->channel,        1, 1, outFile);
    fwrite(&hit->energy,         2, 1, outFile);
    if( isPSD ) fwrite(&hit->energy_short, 2, 1, outFile);
    fwrite(&hit->timestamp,      6, 1, outFile);

  }else if( hit->dataType == DataFormat::Raw){
    fwrite(&dataStartIdentifier,  2, 1, outFile);
    fwrite(&hit->dataSize,        8, 1, outFile);
    fwrite(hit->data, hit->dataSize, 1, outFile);
  }

  /// A short write corrupts the file from here on. ferror() catches it in any format
  /// branch without counting the expected bytes; stop rather than keep appending.
  /// Set the flag BEFORE closing: from now on every hit is dropped, and ReadDataThread
  /// reports it in the DAQ log -- the printf alone goes to a terminal no operator watches.
  if( ferror(outFile) ){
    fileWriteError = true;  /// this hit is lost too
    droppedHitCount ++;
    printf("Digitizer2Gen::%s | write error on '%s'\n", __func__, outFileName);
    CloseOutFile();
    return;
  }

  outFileSize = ftell(outFile);

}


//###########################################
void Digitizer2Gen::Reset(){ SendCommand("/cmd/Reset"); }

void Digitizer2Gen::ProgramBoard(){
  if( !isConnected ) return ;

  //============= Board
  WriteValue("/par/ClockSource"          , "Internal");
  WriteValue("/par/EnClockOutFP"         , "True");
  WriteValue("/par/StartSource"          , "SWcmd");
  WriteValue("/par/GlobalTriggerSource"  , "TrgIn");

  WriteValue("/par/TrgOutMode"      , "Disabled");
  WriteValue("/par/GPIOMode"        , "Disabled");
  WriteValue("/par/BusyInSource"    , "Disabled");
  WriteValue("/par/SyncOutMode"     , "Disabled"); 
  WriteValue("/par/BoardVetoSource" , "Disabled"); 

  WriteValue("/par/RunDelay"  , "0"); // ns, that is for sync time with multi board
  WriteValue("/par/IOlevel"   , "NIM");

  WriteValue("/par/EnAutoDisarmAcq" , "False");
  /// Was a bare WriteValue("/par/EnStatEvents", "true") -- which is exactly the string the
  /// statistics depend on, and it was only reachable from a button nobody presses. Same helper as
  /// StartACQ so the two cannot disagree about the value or the spelling.
  EnsureStatEvents();
  
  WriteValue("/par/BoardVetoWidth"    , "0");
  WriteValue("/par/VolatileClockOutDelay"    , "0");
  WriteValue("/par/PermanentClockOutDelay"    , "0");

  WriteValue("/par/DACoutMode"         , "ChInput");
  WriteValue("/par/DACoutChSelect"     , "0");

  //============== ITL
  WriteValue("/par/ITLAMainLogic"    , "OR"); 
  WriteValue("/par/ITLAMajorityLev"  , "2"); 
  WriteValue("/par/ITLAPairLogic"    , "NONE"); 
  WriteValue("/par/ITLAPolarity"     , "Direct"); 
  WriteValue("/par/ITLAGateWidth"    , "100"); 

  WriteValue("/par/ITLBMainLogic"    , "OR"); 
  WriteValue("/par/ITLBMajorityLev"  , "2"); 
  WriteValue("/par/ITLBPairLogic"    , "NONE"); 
  WriteValue("/par/ITLBPolarity"     , "Direct"); 
  WriteValue("/par/ITLBGateWidth"    , "100"); 

}

void Digitizer2Gen::ProgramChannels(bool testPulse){

  std::string para_prefix = "/ch/0.." + std::to_string(nChannels-1) + "/par/";

  // Channel setting  
  if( testPulse){
    WriteValue((para_prefix + "ChEnable").c_str()  , "false");

    WriteValue((para_prefix + "EventTriggerSource").c_str(), "GlobalTriggerSource");
    WriteValue((para_prefix + "WaveTriggerSource").c_str() , "GlobalTriggerSource"); // EventTriggerSource enought

    WriteValue("/par/GlobalTriggerSource", "SwTrg | TestPulse");
    WriteValue("/par/TestPulsePeriod"    , "1000000"); // 1.0 msec = 1000Hz, tested, 1 trace recording
    WriteValue("/par/TestPulseWidth"     , "1000"); // nsec
    WriteValue("/par/TestPulseLowLevel"  , "0");
    WriteValue("/par/TestPulseHighLevel" , "10000");

  }else{

    //======== Self trigger for each channel 
    WriteValue((para_prefix + "ChEnable").c_str() ,  "True");

    WriteValue((para_prefix + "DCOffset").c_str()           ,  "50");
    WriteValue((para_prefix + "TriggerThr").c_str()         ,  "1000");
    WriteValue((para_prefix + "WaveDataSource").c_str()     ,  "ADC_DATA");
    WriteValue((para_prefix + "PulsePolarity").c_str()      ,  "Positive");
    WriteValue((para_prefix + "ChRecordLengthT").c_str()    ,  "4096");      /// 4096 ns, S and T are not Sync
    WriteValue((para_prefix + "ChPreTriggerT").c_str()      ,  "1000");

    WriteValue((para_prefix + "WaveSaving").c_str()         ,  "OnRequest");
    WriteValue((para_prefix + "WaveResolution").c_str()     ,  "RES8");

    //======== Trigger setting
    WriteValue((para_prefix + "EventTriggerSource").c_str()  , "ChSelfTrigger");
    WriteValue((para_prefix + "WaveTriggerSource").c_str()   , "Disabled"); 
    WriteValue((para_prefix + "ChannelVetoSource").c_str()   , "Disabled"); 
    WriteValue((para_prefix + "ChannelsTriggerMask").c_str() , "0x0");
    WriteValue((para_prefix + "CoincidenceMask").c_str()     , "Disabled");
    WriteValue((para_prefix + "AntiCoincidenceMask").c_str() , "Disabled");
    WriteValue((para_prefix + "CoincidenceLengthT").c_str()  , "0");
    WriteValue((para_prefix + "ADCVetoWidth").c_str()        , "0");

    //======== Other Setting
    WriteValue((para_prefix + "EventSelector").c_str()                , "All");
    WriteValue((para_prefix + "WaveSelector").c_str()                 , "All");
    WriteValue((para_prefix + "EnergySkimLowDiscriminator").c_str()   , "0");
    WriteValue((para_prefix + "EnergySkimHighDiscriminator").c_str()  , "65534");
    WriteValue((para_prefix + "ITLConnect").c_str()                   , "Disabled");

    if( FPGAType == DPPType::PHA){

      WriteValue((para_prefix + "TimeFilterRiseTimeT").c_str()       , "80");   // 80 ns
      WriteValue((para_prefix + "TimeFilterRetriggerGuardT").c_str() , "80");   // 80 ns

      WriteValue((para_prefix + "EnergyFilterLFLimitation").c_str() , "Off");
  
      //======== Trapezoid setting
      WriteValue((para_prefix + "EnergyFilterRiseTimeT").c_str()       , "496");   //  496 ns
      WriteValue((para_prefix + "EnergyFilterFlatTopT").c_str()        , "1600");  // 1600 ns
      WriteValue((para_prefix + "EnergyFilterPoleZeroT").c_str()       , "50000"); // 50 us
      WriteValue((para_prefix + "EnergyFilterPeakingPosition").c_str() , "20");   // 20 % = Flatup * 20% = 320 ns
      WriteValue((para_prefix + "EnergyFilterBaselineGuardT").c_str()   , "800");  // 800 ns
      WriteValue((para_prefix + "EnergyFilterPileupGuardT").c_str()     , "80");   // 80 ns
      WriteValue((para_prefix + "EnergyFilterBaselineAvg").c_str()     , "Medium"); // 1024 sample
      WriteValue((para_prefix + "EnergyFilterFineGain").c_str()        , "1.0");
      WriteValue((para_prefix + "EnergyFilterPeakingAvg").c_str()      , "LowAVG");

      //======== Probe Setting
      WriteValue((para_prefix + "WaveAnalogProbe0").c_str()  , "ADCInput");
      WriteValue((para_prefix + "WaveAnalogProbe1").c_str()  , "EnergyFilterMinusBaseline");
      WriteValue((para_prefix + "WaveDigitalProbe0").c_str() , "Trigger");
      WriteValue((para_prefix + "WaveDigitalProbe1").c_str() , "EnergyFilterPeaking");
      WriteValue((para_prefix + "WaveDigitalProbe2").c_str() , "TimeFilterArmed");
      WriteValue((para_prefix + "WaveDigitalProbe3").c_str() , "EnergyFilterPeakReady");

    }

    if( FPGAType == DPPType::PSD ){

      WriteValue((para_prefix + "WaveAnalogProbe0").c_str()   ,  "ADCInput");
      WriteValue((para_prefix + "WaveAnalogProbe1").c_str()   ,  "CFDFilter");
      WriteValue((para_prefix + "WaveDigitalProbe0").c_str()  ,  "Trigger");
      WriteValue((para_prefix + "WaveDigitalProbe1").c_str()  ,  "LongGate");
      WriteValue((para_prefix + "WaveDigitalProbe2").c_str()  ,  "ShortGate");
      WriteValue((para_prefix + "WaveDigitalProbe3").c_str()  ,  "ChargeReady");

      //=========== QDC
      WriteValue((para_prefix + "GateLongLengthT").c_str()                ,  "400");
      WriteValue((para_prefix + "GateShortLengthT").c_str()               ,  "100");
      WriteValue((para_prefix + "GateOffsetT").c_str()                    ,  "50");
      WriteValue((para_prefix + "LongChargeIntegratorPedestal").c_str()   ,  "0");
      WriteValue((para_prefix + "ShortChargeIntegratorPedestal").c_str()  ,  "0");
      WriteValue((para_prefix + "EnergyGain").c_str()                     ,  "x1");

      //=========== Discrimination
      WriteValue((para_prefix + "TriggerFilterSelection").c_str()         ,  "LeadingEdge");
      WriteValue((para_prefix + "CFDDelayT").c_str()                      ,  "32");
      WriteValue((para_prefix + "CFDFraction").c_str()                    ,  "25");
      WriteValue((para_prefix + "TimeFilterSmoothing").c_str()            ,  "Disabled");
      WriteValue((para_prefix + "ChargeSmoothing").c_str()                ,  "Disabled");
      WriteValue((para_prefix + "SmoothingFactor").c_str()                ,  "1");
      WriteValue((para_prefix + "PileupGap").c_str()                      ,  "1000");

      //=========== Input
      WriteValue((para_prefix + "ADCInputBaselineAvg").c_str()            ,  "MediumHigh");
      WriteValue((para_prefix + "AbsoluteBaseline").c_str()               ,  "1000");
      WriteValue((para_prefix + "ADCInputBaselineGuardT").c_str()         ,  "0");
      WriteValue((para_prefix + "TimeFilterRetriggerGuardT").c_str()      ,  "8");
      WriteValue((para_prefix + "TriggerHysteresis").c_str()              ,  "Enabled");
      
      //========== Other
      WriteValue((para_prefix + "NeutronThreshold").c_str()               ,  "0");
      WriteValue((para_prefix + "EventNeutronReject").c_str()             ,  "Disabled");
      WriteValue((para_prefix + "WaveNeutronReject").c_str()              ,  "Disabled");

    }

  }
}

void Digitizer2Gen::PrintBoardSettings(){

  for(int i = 0; i < (int) boardSettings.size(); i++){
    if( boardSettings[i].ReadWrite() == RW::WriteOnly) continue;
    
    //--- exclude some TempSens for Not VX2745
    if( ModelName != "VX2745" && 
        ( boardSettings[i].GetPara() == PHA::DIG::TempSensADC1.GetPara() ||
          boardSettings[i].GetPara() == PHA::DIG::TempSensADC2.GetPara() ||
          boardSettings[i].GetPara() == PHA::DIG::TempSensADC3.GetPara() ||
          boardSettings[i].GetPara() == PHA::DIG::TempSensADC4.GetPara() ||
          boardSettings[i].GetPara() == PHA::DIG::TempSensADC5.GetPara() ||
          boardSettings[i].GetPara() == PHA::DIG::TempSensADC6.GetPara() ) ) {
      continue;
    }

    printf("%-45s  %d  %s\n", boardSettings[i].GetFullPara().c_str(),  
                              boardSettings[i].ReadWrite() ,
                              boardSettings[i].GetValue().c_str());
  }

  if( ModelName == "VX2745" && FPGAType == DPPType::PHA) {
    for(int i = 0; i < 4 ; i ++){
      printf("%-45s  %d  %s\n", VGASetting[i].GetFullPara(i).c_str(), 
                                VGASetting[i].ReadWrite(), 
                                VGASetting[i].GetValue().c_str());
    }
  }

  /// Match ReadAllSettings()/SaveSettingsToFile(): InputDelay exists only when
  /// CupVer >= 2023091800 AND the model is not VX2730.
  if( CupVer >= 2023091800 && ModelName != "VX2730" ){
    for(int idx = 0; idx < 16 ; idx ++ ){
      printf("%-45s  %d  %s\n", InputDelay[idx].GetFullPara(idx).c_str(), 
                                InputDelay[idx].ReadWrite(), 
                                InputDelay[idx].GetValue().c_str());
    }
  }

  for( int i = 0; i < (int) LVDSSettings[0].size(); i++){
    for( int index = 0; index < 4; index++){
      if( LVDSSettings[index][i].ReadWrite() == RW::WriteOnly) continue;
      printf("%-45s  %d  %s\n", LVDSSettings[index][i].GetFullPara(index).c_str(), 
                                LVDSSettings[index][i].ReadWrite(),
                                LVDSSettings[index][i].GetValue().c_str());
    }
  }

}

void Digitizer2Gen::PrintChannelSettings(unsigned short ch){

  for( int i = 0; i < (int) chSettingTable.size(); i++){
    if( chSettingTable[i].ReadWrite() == RW::WriteOnly) continue;
    printf("%-45s  %d  %s\n", chSettingTable[i].GetFullPara(ch, nChannels).c_str(), 
                              chSettingTable[i].ReadWrite(),
                              GetChValue(ch, i).c_str());
  }
}

std::string Digitizer2Gen::ErrorMsg(const char * funcName, int ret){
  printf("======== %s | %5d | %s\n",__func__, serialNumber, funcName);
  char msg[1024];
  int ec = CAEN_FELib_GetErrorDescription((CAEN_FELib_ErrorCode) ret, msg);
  if (ec != CAEN_FELib_Success) {
    std::string errMsg = __func__;
    errMsg += " failed";
    printf("%s failed\n", __func__);
    return errMsg;
  }
  if( ret != CAEN_FELib_Stop ) printf("Error msg (%d): %s\n", ret, msg);
  return msg;
}

//^===================================================== Settings
void Digitizer2Gen::ReadAllSettings(){
  if( !isConnected ) return;

  printf("Digitizer2Gen::%s | %s \n", __func__, FPGAType.c_str());

  for(int i = 0; i < (int) boardSettings.size(); i++){
    if( boardSettings[i].ReadWrite() == RW::WriteOnly) continue;

    // here TempSens is same for PHA and PSD
    if( ModelName == "VX2740" && boardSettings[i].GetPara() != PHA::DIG::TempSensADC0.GetPara()) continue;

    if( ModelName != "VX2740" && 
      (boardSettings[i].GetPara() == PHA::DIG::FreqSensCore.GetPara() ||  
       boardSettings[i].GetPara() == PHA::DIG::DutyCycleSensDCDC.GetPara()
      )
    ) continue;
    ReadValue(boardSettings[i]);
  }

  if( ModelName == "VX2745") for(int i = 0; i < 4 ; i ++) ReadValue(VGASetting[i], i);

  if( ModelName != "VX2730"){
    if( CupVer >= 2023091800 ) for( int idx = 0; idx < 16; idx++) ReadValue(InputDelay[idx], idx, false);
  }

  for( int index = 0; index < 4; index++){
    for( int i = 0; i < (int) LVDSSettings[index].size(); i++){
      if( LVDSSettings[index][i].ReadWrite() == RW::WriteOnly) continue;
      ReadValue(LVDSSettings[index][i], index, false);
      //printf("%d %d | %s | %s \n", index, i, LVDSSettings[index][i].GetPara().c_str(), LVDSSettings[index][i].GetValue().c_str());
    }
  }

  for(int ch = 0; ch < nChannels ; ch++ ){
    for( int i = 0; i < (int) chSettingTable.size(); i++){
      if( chSettingTable[i].ReadWrite() == RW::WriteOnly) continue;
      if( ModelName != "VX2730" && chSettingTable[i].GetPara() == PSD::CH::ChGain.GetPara()) continue;
      ReadValue(chSettingTable[i], ch);
    }
  }

}

int Digitizer2Gen::SaveSettingsToFile(const char * saveFileName, bool setReadOnly){
  if( saveFileName != NULL) settingFileName = saveFileName;

  int totCount = 0;
  int count = 0;
  FILE * saveFile = fopen(settingFileName.c_str(), "w");
  if( saveFile ){
    for(int i = 0; i < (int) boardSettings.size(); i++){
      if( boardSettings[i].ReadWrite() == RW::WriteOnly) continue;
      totCount ++;
      //--- exclude Gateway
      if( boardSettings[i].GetPara() == PHA::DIG::Gateway.GetPara()) {
        totCount --;
        continue;
      }

      //--- exclude some TempSens for Not VX2745
      if( ModelName != "VX2745" &&
         ( boardSettings[i].GetPara() == PHA::DIG::TempSensADC1.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::TempSensADC2.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::TempSensADC3.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::TempSensADC4.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::TempSensADC5.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::TempSensADC6.GetPara() ) ) {
        totCount --;
        continue;
      }

      //--- exclude FreqSensCore, DutyCycleSensDCDC for non-VX2740 (not readable)
      if( ModelName != "VX2740" &&
         ( boardSettings[i].GetPara() == PHA::DIG::FreqSensCore.GetPara() ||
           boardSettings[i].GetPara() == PHA::DIG::DutyCycleSensDCDC.GetPara() ) ) {
        totCount --;
        continue;
      }

      //--- for VX2740, only TempSensADC0 is readable
      if( ModelName == "VX2740" && boardSettings[i].ReadWrite() == RW::ReadOnly &&
          boardSettings[i].GetPara() != PHA::DIG::TempSensADC0.GetPara() ) {
        totCount --;
        continue;
      }

      if( boardSettings[i].GetValue() == "") {
        printf(" No value for %s \n", boardSettings[i].GetPara().c_str());
        continue;
      }
      fprintf(saveFile, "%-45s!%d!%4d!%s\n", boardSettings[i].GetFullPara().c_str(),  
                                             boardSettings[i].ReadWrite(),
                                             8000 + i, 
                                             boardSettings[i].GetValue().c_str());
      count ++;
    }

    if( CupVer >= 2023091800 && ModelName != "VX2730" ){
      for( int idx = 0; idx < 16; idx ++){
        totCount ++;
        if( InputDelay[idx].GetValue() == "" ) {
          printf(" No value for %s \n", InputDelay[idx].GetPara().c_str());
          continue;
        }
        fprintf(saveFile, "%-45s!%d!%4d!%s\n", InputDelay[idx].GetFullPara(idx).c_str(), 
                                              InputDelay[idx].ReadWrite(), 
                                              9050 + idx,
                                              InputDelay[idx].GetValue().c_str());
        count ++;
      }
    }

    if( ModelName == "VX2745" && FPGAType == DPPType::PHA) {
      for(int i = 0; i < 4 ; i ++){
        totCount ++;
        if( VGASetting[i].GetValue() == "" ) {
          printf(" No value for %s \n", VGASetting[i].GetPara().c_str());
          continue;
        }
        fprintf(saveFile, "%-45s!%d!%4d!%s\n", VGASetting[i].GetFullPara(i).c_str(), 
                                              VGASetting[i].ReadWrite(), 
                                              9000 + i,
                                              VGASetting[i].GetValue().c_str());
        count ++;
      }
    }

    for( int i = 0; i < (int) LVDSSettings[0].size(); i++){
      for( int index = 0; index < 4; index++){
        if( LVDSSettings[index][i].ReadWrite() == RW::WriteOnly) continue;
        totCount ++;
        if( LVDSSettings[index][i].GetValue() == "") {
          printf(" No value for %s \n", LVDSSettings[index][i].GetPara().c_str());
          continue;
        }
        fprintf(saveFile, "%-45s!%d!%4d!%s\n", LVDSSettings[index][i].GetFullPara(index).c_str(), 
                                               LVDSSettings[index][i].ReadWrite(),
                                               7000 + 4 * i + index,
                                               LVDSSettings[index][i].GetValue().c_str());
        count ++;
      }
    }

    for( int i = 0; i < (int) chSettingTable.size(); i++){
      for(int ch = 0; ch < nChannels ; ch++ ){
        if( chSettingTable[i].ReadWrite() == RW::WriteOnly) continue;
        //--- exclude ChGain for non-VX2730 (not readable)
        if( ModelName != "VX2730" && chSettingTable[i].GetPara() == PSD::CH::ChGain.GetPara()) {
          continue;
        }
        totCount ++;
        if( GetChValue(ch, i) == "") {
          printf("[%i] No value for %s , ch-%02d\n", i, chSettingTable[i].GetPara().c_str(), ch);
          continue;
        }
        fprintf(saveFile, "%-45s!%d!%4d!%s\n", chSettingTable[i].GetFullPara(ch, nChannels).c_str(), 
                                               chSettingTable[i].ReadWrite(),
                                               ch*100 + i,
                                               GetChValue(ch, i).c_str());
        count ++;
      }
    }

    /// A failed fprintf leaves a truncated settings file that LoadSettingsFromFile()
    /// would read back as valid. Report it and do not treat the file as complete.
    if( ferror(saveFile) ){
      printf("Digitizer2Gen::%s | write error on '%s'\n", __func__, settingFileName.c_str());
      fclose(saveFile);
      return -1;
    }

    if( fclose(saveFile) != 0 ){
      printf("Digitizer2Gen::%s | close error on '%s'\n", __func__, settingFileName.c_str());
      return -1;
    }

    if( count != totCount ) {
      printf("!!!!! some setting is empty. !!!!!! ");
      return -1;
    }

    if( setReadOnly ){
      /// settingFileName, not saveFileName: the parameter defaults to NULL (meaning "reuse the
      /// stored name"), and chmod(NULL, ...) is undefined. settingFileName is the name actually
      /// written to, whichever way the caller asked.
      int result = chmod(settingFileName.c_str(), S_IRUSR | S_IRGRP | S_IROTH);
      if( result != 0 ) printf("somewrong when set file (%s) to read only.", settingFileName.c_str());
    }

    //printf("Saved setting files to %s\n", saveFileName);
    return 1;

  }else{
    //printf("Save file accessing error.");
  }

  return 0;
}

int Digitizer2Gen::ReadAndSaveSettingsToFile(const char *saveFileName){
  ReadAllSettings();
  return SaveSettingsToFile(saveFileName);
}

//^=================================  the setting file as data (master 033f4c3 + 2305dfd)
///
/// Everything in this block exists so a setting file can be COMPARED with a board instead of only
/// poured into it. That is not a nicety here: opening the digitizers used to write the whole file to
/// every board, unconditionally, so a board deliberately left different at the end of yesterday's
/// run was erased this morning -- with no list of what had been changed and no chance to say no.
/// master's answer is to parse the file, diff it against what the board itself reported, show the
/// operator the difference, and write only the entries that differ, and only when asked. The dialog
/// is MainWindow::PromptSettingsRestore; this is the data layer it stands on.

/// Only a VX2745 running PHA has VGA settings -- in the sense that matters here: it is the condition
/// SaveSettingsToFile() writes those lines under, so it is the condition under which their ids mean
/// anything. A file from another model has no 9000-range lines at all; this model on other firmware
/// would have them in the file and nowhere in memory.
static bool FitsVGA(const std::string & model, const std::string & fpga){
  return model == "VX2745" && fpga == DPPType::PHA;
}

bool Digitizer2Gen::ReadSettingsFile(const char * fileName, std::vector<SettingLine> & lines){
  lines.clear();
  FILE * f = fopen(fileName, "r");
  if( !f ) return false;

  char line[512];
  while( fgets(line, sizeof(line), f) != NULL ){
    SettingLine sl;
    std::string idStr, rwStr;
    char * token = std::strtok(line, "!");
    int count = 0;
    while( token != nullptr && count <= 3 ){
      /// Trim the ENDS only. The old loader used remove_if() to strip every space in a token, which
      /// also collapsed spaces INSIDE a value: "SwTrg | TestPulse" (the form ProgramChannels()
      /// writes) came back as "SwTrg|TestPulse" and was written to the board in that shape.
      token[std::strcspn(token, "\n")] = '\0';
      char * beg = token;
      while( *beg != '\0' && std::isspace((unsigned char) *beg) ) beg++;
      char * end = beg + std::strlen(beg);
      while( end > beg && std::isspace((unsigned char) *(end-1)) ) end--;
      *end = '\0';
      if( count == 0 ) sl.para = beg;
      if( count == 1 ) rwStr = beg;
      if( count == 2 ) idStr = beg;
      if( count == 3 ) sl.value = beg;
      count ++;
      token = std::strtok(nullptr, "!");
    }
    if( count < 4 ) continue;                     // not a setting line: comment, blank, truncated
    sl.rw = atoi(rwStr.c_str());

    /// The id is taken literally or not at all. atoi() -- what the loader this replaces used, and what
    /// master's ReadSettingsFile still does -- maps "abc", "" and "12x" all to 0, and id 0 is a REAL
    /// setting: channel 0's first channel parameter. A stray line would then be diffed against that
    /// parameter and, on a restore, WRITTEN to it. strtol with the end pointer checked makes a bad
    /// line merely unknown (id -1, skipped by DiffWithSettings) instead of misdirected.
    errno = 0;
    char * rest = nullptr;
    const long id = std::strtol(idStr.c_str(), &rest, 10);
    const bool ok = !idStr.empty() && rest && *rest == '\0' && errno == 0 && id >= 0 && id <= INT_MAX;
    sl.id = ok ? (int) id : -1;
    if( !ok && !idStr.empty() ){
      printf("Digitizer2Gen::%s | ignoring line with bad id |%s| (%s)\n", __func__,
             idStr.c_str(), sl.para.c_str());
    }
    lines.push_back(sl);
  }
  fclose(f);
  return true;
}

bool Digitizer2Gen::SameSettingValue(const std::string & a, const std::string & b, double step){
  auto trim = [](std::string s){
    size_t p = s.find_first_not_of(" \t"); if( p == std::string::npos ) return std::string();
    return s.substr(p, s.find_last_not_of(" \t") - p + 1); };
  auto lower = [](std::string s){ for( char & c : s ) c = (char) std::tolower((unsigned char) c); return s; };
  const std::string x = trim(a), y = trim(b);
  if( x == y ) return true;
  /// numbers by value: "50" vs "50.000000", "1e3" vs "1000"
  char * ex = nullptr; char * ey = nullptr;
  const double dx = std::strtod(x.c_str(), &ex), dy = std::strtod(y.c_str(), &ey);
  if( !x.empty() && !y.empty() && *ex == '\0' && *ey == '\0' ){
    /// Half a step, not an absolute epsilon: the board keeps DC offset 30 as 29.999, and a tolerance
    /// loose enough for that would call 0.001 and 0.002 the same setting on a parameter whose step
    /// IS 0.001. The 1e-9 floor exists only so a step-less parameter still tells 0 from 1e-12.
    const double tol = std::max( step > 0 ? 0.5 * step * (1 - 1e-9) : 0.0, 1e-9 + 1e-7 * std::max(std::fabs(dx), std::fabs(dy)) );
    return std::fabs(dx - dy) <= tol;
  }
  /// source lists: "TrgIn | SwTrg" == "SwTrg|TrgIn". Order is not meaningful to the board -- it is a
  /// set written into one parameter -- so a re-save must not read as a change.
  if( x.find('|') != std::string::npos || y.find('|') != std::string::npos ){
    auto split = [&](const std::string & s){
      std::vector<std::string> v;
      size_t p = 0;
      while( true ){
        const size_t q = s.find('|', p);
        v.push_back(lower(trim(s.substr(p, q == std::string::npos ? std::string::npos : q - p))));
        if( q == std::string::npos ) break;
        p = q + 1;
      }
      std::sort(v.begin(), v.end());
      return v;
    };
    return split(x) == split(y);
  }
  return lower(x) == lower(y);
}

const Reg * Digitizer2Gen::RegForId(int id, int * index) const {
  if( index ) *index = -1;
  if( id < 0 ) return nullptr;

  if( id < 7000 ){
    const int ch = id / 100, slot = id % 100;
    /// chValue[ch] is sized to chSettingTable by SetChSettingTable(), never one without the other
    /// (ClassDigitizer2Gen.h:155), so one bound would do -- but check the array this goes on to index
    /// (CachedValueForId reads chValue[ch]) as well as the table the Reg is read from.
    if( ch < nChannels && ch < MaxNumberOfChannel && slot < (int) chSettingTable.size() ){
      if( index ) *index = ch;
      return &chSettingTable[slot];
    }
  }else if( id < 8000 ){
    const int lane = (id - 7000) % 4, row = (id - 7000) / 4;    // written as 7000 + 4*row + lane
    if( lane < (int)(sizeof LVDSSettings / sizeof LVDSSettings[0])
        && row < (int) LVDSSettings[lane].size() ){
      if( index ) *index = lane;
      return &LVDSSettings[lane][row];
    }
  }else if( id < 9000 ){
    if( id - 8000 < (int) boardSettings.size() ){
      return &boardSettings[id - 8000];              // a board parameter's path carries no index
    }
  }else if( id < 9050 ){
    if( id - 9000 < (int)(sizeof VGASetting / sizeof VGASetting[0]) && FitsVGA(ModelName, FPGAType) ){
      if( index ) *index = id - 9000;
      return &VGASetting[id - 9000];
    }
  }else{                                             // 9050 and up: the InputDelay group
    /// The same firmware gate SaveSettingsToFile() writes these under. An id in this range on a board
    /// that cannot have InputDelay is not a difference: it is a line from a different board.
    if( CupVer >= 2023091800 && ModelName != "VX2730"
        && id - 9050 < (int)(sizeof InputDelay / sizeof InputDelay[0]) ){
      if( index ) *index = id - 9050;
      return &InputDelay[id - 9050];
    }
  }
  return nullptr;
}

double Digitizer2Gen::StepForId(int id) const {
  const Reg * r = RegForId(id);
  if( r == nullptr ) return 0;
  const ANSTYPE t = r->GetAnswerType();
  if( (t != ANSTYPE::INTEGER && t != ANSTYPE::FLOAT) || r->GetAnswers().size() < 3 ) return 0;
  return atof(r->GetAnswers()[2].first.c_str());
}

std::string Digitizer2Gen::CachedValueForId(int id, bool * known) const {
  int index = -1;
  const Reg * r = RegForId(id, &index);
  if( known ) *known = (r != nullptr);
  if( r == nullptr ) return "";
  /// A channel parameter's VALUE is not in the table: chSettingTable holds one Reg per SETTING,
  /// shared by all channels, and the values live per channel in chValue[]. Every other group keeps
  /// its value in its own Reg. That is the one place this differs from master's same-named function,
  /// and it differs because this class stores channel values that way (see GetChValue()).
  if( r->GetType() == TYPE::CH ) return GetChValue(index, id % 100);
  return r->GetValue();
}

std::vector<Digitizer2Gen::SettingDiff> Digitizer2Gen::DiffWithSettings(const std::vector<SettingLine> & lines) const {
  std::vector<SettingDiff> diffs;
  for( const SettingLine & l : lines ){
    if( l.rw != RW::ReadWrite || l.id < 0 ) continue;           // read-only lines are never written
    bool known = false;
    const std::string cur = CachedValueForId(l.id, &known);
    if( !known || SameSettingValue(cur, l.value, StepForId(l.id)) ) continue;
    int index = -1;
    RegForId(l.id, &index);
    diffs.push_back({ l.para, l.id, index, cur, l.value });
  }
  return diffs;
}

int Digitizer2Gen::ApplySettings(const std::vector<SettingLine> & lines, int * nWritten){
  int nW = 0, nFail = 0;
  for( const SettingDiff & d : DiffWithSettings(lines) ){
    nW ++;
    if( !WriteValue(d.para.c_str(), d.fileValue.c_str(), false) ){
      nFail ++;
      printf("ApplySettings|%d| REFUSED %s = %s\n", serialNumber, d.para.c_str(), d.fileValue.c_str());
    }
  }
  /// The writes above do not put the read-back into memory: re-read, so memory holds what the board
  /// ACTUALLY took -- which is what the panel, and the next diff, are going to trust.
  if( nW > 0 && isConnected ) ReadAllSettings();
  if( nWritten ) *nWritten = nW;
  return nFail;
}

bool Digitizer2Gen::LoadSettingsFromFile(const char * loadFileName, int * nRefused){

  if( loadFileName != NULL) settingFileName = loadFileName;
  /// Zeroed UP FRONT: every path out of this function then leaves a truthful count, including the
  /// not-connected one, where "0 refused" means "nothing was written at all" -- which is exactly
  /// what it means.
  if( nRefused ) *nRefused = 0;

  std::vector<SettingLine> lines;
  if( !ReadSettingsFile(settingFileName.c_str(), lines) ){
    printf("Fail to opened %s\n", settingFileName.c_str());
    return false;
  }
  printf("Opened %s\n", settingFileName.c_str());

  /// Not connected (a dummy, or a board closed under us): there is nothing to write, so the file's
  /// values go into memory and the panel shows the file. This is the ONE case where memory stops
  /// being the board -- which is exactly why DigiManager::LoadSettings refuses a dummy rather than
  /// passing this `true` on (LOAD-SILENT, f3f968c).
  if( !isConnected ){
    int nApplied = 0, nUnknown = 0;
    for( const SettingLine & l : lines ){
      int index = -1;
      const Reg * r = RegForId(l.id, &index);
      if( r == nullptr ){ nUnknown++; continue; }              // no place for it on this board
      if( r->GetType() == TYPE::CH ) chValue[index][l.id % 100] = l.value;
      else const_cast<Reg *>(r)->SetValue(l.value.c_str());
      nApplied++;
    }
    /// Counted, because "the file was loaded" and "the file was loaded, and 40 of its lines are for
    /// a different model than this board" are two different statements, and the second one is the
    /// case where the panel ends up showing something the file did not say.
    printf("LoadSettingsFromFile|%d| not connected: %d value(s) into memory, %d line(s) unknown to "
           "this board -- '%s'\n", serialNumber, nApplied, nUnknown, settingFileName.c_str());
    return true;
  }

  /// Connected: memory is the board, so only the entries that DIFFER need writing. The wholesale
  /// write this replaces cost one CAEN write per line -- several hundred, for a file that in practice
  /// matches the board almost everywhere.
  int nWritten = 0;
  const int nFail = ApplySettings(lines, &nWritten);
  printf("LoadSettingsFromFile|%d| %d setting(s) differed from the board and were written -- '%s'\n",
         serialNumber, nWritten, settingFileName.c_str());
  /// A refused write means the load did not happen, which is not a detail to bury in the console:
  /// fail, and hand the count to the caller so its message can say why (DigiManager::LoadSettings
  /// puts it in `why`, and the panel shows that).
  if( nFail > 0 ){
    printf("LoadSettingsFromFile|%d| %d write(s) REJECTED by the board -- '%s'\n",
           serialNumber, nFail, settingFileName.c_str());
    if( nRefused ) *nRefused = nFail;
    return false;
  }
  return true;

}

/// Every index is bounded here. The arrays have very different lengths -- chSettings[64],
/// VGASetting[4], LVDSSettings[4], InputDelay[16] -- and ch_index reaches this from panel code and
/// from a user-supplied Mapping.h, so a channel number landing on the VGA or LVDS case walks off
/// the end of a Reg array and reads std::strings out of unrelated memory. Same guard style as
/// GetChSettingByName() below.
std::string Digitizer2Gen::GetSettingValueFromMemory(const Reg para, unsigned int ch_index) {
  int index = FindIndex(para);
  if( index < 0 ) return "invalid";
  const unsigned int ch = ch_index;
  switch (para.GetType()){
    case TYPE::DIG:
      return ( index < (int) boardSettings.size() ) ? boardSettings[index].GetValue() : "invalid";
    case TYPE::CH:
      if( ch >= MaxNumberOfChannel || index >= (int) chValue[ch].size() ) return "invalid";
      return chValue[ch][index];
    case TYPE::VGA:
      return ( ch < 4 ) ? VGASetting[ch].GetValue() : "invalid";
    case TYPE::LVDS:
      if( ch >= 4 || index >= (int) LVDSSettings[ch].size() ) return "invalid";
      return LVDSSettings[ch][index].GetValue();
    case TYPE::GROUP:
      return ( ch < MaxNumberOfGroup ) ? InputDelay[ch].GetValue() : "invalid";
    default : return "invalid";
  }
  return "no such parameter";
}

//^============================================ Broker cache plumbing
/// Path form matches Reg::GetFullPara() exactly, so a broker client can apply the dump with
/// SetSettingValueFromPath() and every cache entry lands where ReadValue()/WriteValue() keep it.
void Digitizer2Gen::DumpSettingsCache(std::vector<std::pair<std::string, std::string>> & out) const {
  for( int i = 0; i < (int) boardSettings.size(); i++ )
    out.push_back({ boardSettings[i].GetFullPara(), boardSettings[i].GetValue() });

  for( int ch = 0; ch < nChannels && ch < MaxNumberOfChannel; ch++ )
    for( int i = 0; i < (int) chSettingTable.size(); i++ )
      out.push_back({ chSettingTable[i].GetFullPara(ch, nChannels), GetChValue(ch, i) });

  for( int i = 0; i < 4; i++ ){
    out.push_back({ VGASetting[i].GetFullPara(i), VGASetting[i].GetValue() });
    for( int j = 0; j < (int) LVDSSettings[i].size(); j++ )
      out.push_back({ LVDSSettings[i][j].GetFullPara(i), LVDSSettings[i][j].GetValue() });
  }
  for( int i = 0; i < MaxNumberOfGroup; i++ )
    out.push_back({ InputDelay[i].GetFullPara(i), InputDelay[i].GetValue() });
}

/// Inverse of the dump. Also accepts the wildcard channel form the CLI writes with
/// (/ch/0..63/par/X) and applies it to every channel in the range, so a broadcast of a
/// bulk write updates the whole range in the client cache. Returns false only for an
/// unparseable path or an unknown parameter name -- a stale name in a dump is not an error.
bool Digitizer2Gen::SetSettingValueFromPath(const std::string & path, const std::string & value) {
  // /par/Name
  if( path.rfind("/par/", 0) == 0 ){
    int index = LookUp(boardMap, path.substr(5));
    if( index < 0 || index >= (int) boardSettings.size() ) return false;
    boardSettings[index].SetValue(value);
    return true;
  }
  if( path.rfind("/ch/", 0) != 0 && path.rfind("/lvds/", 0) != 0 &&
      path.rfind("/vga/", 0) != 0 && path.rfind("/group/", 0) != 0 ) return false;

  // split "<prefix>/<range-or-index>/<par|cmd>/Name", e.g. /ch/0/par/ChEnable
  /// The four tokens are prefix, index, kind, name -- three slashes after the prefix.
  /// (This split was once off by one level: idxStr captured the PREFIX, kind captured the
  /// INDEX, so kind != "par" rejected EVERY /ch/ /lvds/ /vga/ /group/ path and only board
  /// /par/ names ever applied -- which is why a CLI channel write never showed in the GUI.)
  size_t slash1 = path.find('/', 1);                       // after the prefix word
  if( slash1 == std::string::npos ) return false;
  size_t slash2 = path.find('/', slash1 + 1);              // after the index token
  if( slash2 == std::string::npos ) return false;
  std::string idxStr = path.substr(slash1 + 1, slash2 - slash1 - 1); // "0" or "0..63"
  size_t slash3 = path.find('/', slash2 + 1);              // after the kind token
  if( slash3 == std::string::npos ) return false;
  std::string kind = path.substr(slash2 + 1, slash3 - slash2 - 1);   // "par" or "cmd"
  std::string name = path.substr(slash3 + 1);
  if( kind != "par" ) return false;                        // /cmd/ paths are commands, not settings

  // channel range: "0..63" (wildcard) or a single index
  int lo = 0, hi = 1;
  bool isCh = path.rfind("/ch/", 0) == 0;
  size_t dots = idxStr.find("..");
  if( isCh ){
    if( dots == std::string::npos ){ lo = atoi(idxStr.c_str()); hi = lo + 1; }
    else { lo = atoi(idxStr.c_str()); hi = atoi(idxStr.c_str() + dots + 2) + 1; }
    if( lo < 0 || hi > nChannels || hi <= lo ) return false;
  }

  if( isCh ){
    int index = LookUp(chMap, name);
    if( index < 0 ) return false;
    for( int ch = lo; ch < hi && ch < MaxNumberOfChannel; ch++ )
      if( index < (int) chValue[ch].size() ) chValue[ch][index] = value;
    return true;
  }
  if( path.rfind("/lvds/", 0) == 0 ){
    int g = atoi(idxStr.c_str());
    if( g < 0 || g >= 4 ) return false;
    int index = LookUp(LVDSMap, name);
    if( index < 0 || index >= (int) LVDSSettings[g].size() ) return false;
    LVDSSettings[g][index].SetValue(value);
    return true;
  }
  if( path.rfind("/vga/", 0) == 0 ){
    int g = atoi(idxStr.c_str());
    if( g < 0 || g >= 4 ) return false;
    VGASetting[g].SetValue(value);                         // the vector holds only VGAGain
    return true;
  }
  int g = atoi(idxStr.c_str());                            // /group/
  if( g < 0 || g >= MaxNumberOfGroup ) return false;
  InputDelay[g].SetValue(value);
  return true;
}

std::string Digitizer2Gen::GetBoardSettingByName(const std::string & name, bool * found) const {
  const int index = LookUp(boardMap, name);
  if( index < 0 || index >= (int) boardSettings.size() ){
    if( found ) *found = false;
    return "";
  }
  if( found ) *found = true;
  return boardSettings[index].GetValue();
}

std::string Digitizer2Gen::GetChSettingByName(const std::string & name, int ch, bool * found) const {
  const int index = LookUp(chMap, name);
  if( index < 0 || ch < 0 || ch >= MaxNumberOfChannel || index >= (int) chValue[ch].size() ){
    if( found ) *found = false;
    return "";
  }
  if( found ) *found = true;
  return chValue[ch][index];
}
