#include "ClassDigitizer2Gen.h"

#include <cstring>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sys/stat.h>

Digitizer2Gen::Digitizer2Gen(){  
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

  handle = 0;
  ep_handle = 0;
  stat_handle = 0;
  isConnected = false;
  isDummy = false;

  serialNumber = 0;
  FPGAType = "";
  nChannels = 0;
  tick2ns = 0;
  CupVer = 0;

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

  /// Nothing is known about the board yet, so claim the fewest sensors any model has. Raised by
  /// ResolveModelSensors() once ModelName has been read. A dummy never gets that far and keeps 1.
  nTempSensADC = 1;

  SetFirmwareTables(false);

}

void Digitizer2Gen::SetFirmwareTables(bool isPSD){
  const std::vector<Reg> & dig  = isPSD ? PSD::DIG::AllSettings  : PHA::DIG::AllSettings;
  const std::vector<Reg> & ch   = isPSD ? PSD::CH::AllSettings   : PHA::CH::AllSettings;
  const std::vector<Reg> & lvds = isPSD ? PSD::LVDS::AllSettings : PHA::LVDS::AllSettings;

  boardSettings = dig;
  SetChSettingTable(ch);
  for( int index = 0 ; index < 4; index ++) {
    VGASetting[index] = isPSD ? PSD::VGA::VGAGain : PHA::VGA::VGAGain;
    LVDSSettings[index] = lvds;
  }
  for( int idx = 0; idx < 16; idx ++){
    InputDelay[idx] = isPSD ? PSD::GROUP::InputDelay : PHA::GROUP::InputDelay;
  }

  boardMap.clear();
  LVDSMap.clear();
  chMap.clear();
  for( int i = 0; i < (int) dig.size(); i++)  boardMap[dig[i].GetPara()] = i;
  for( int i = 0; i < (int) lvds.size(); i++) LVDSMap[lvds[i].GetPara()] = i;
  for( int i = 0; i < (int) ch.size(); i++)   chMap[ch[i].GetPara()] = i;
}

/// Point the channel parameters at a firmware's table and give every channel -- all 64, not just
/// the ones this board has -- a matching row of empty values. Sizing all 64 is what makes the
/// stale-slot case impossible: an index that is in range for the table is in range for every
/// channel, whatever the board reported.
void Digitizer2Gen::SetChSettingTable(const std::vector<Reg> & table){
  chSettingTable = table;
  for( int ch = 0; ch < MaxNumberOfChannel; ch ++){
    chValue[ch].assign(chSettingTable.size(), "");
  }
}

void Digitizer2Gen::SetDummy(unsigned int sn){

  isDummy = true;
  serialNumber = sn;
  nChannels = 64;
  FPGAType = "DPP_PHA";
  isPSD = false;
  isSupportedFw = true;
}

//########################################### Read Write

/// Look-up only: operator[] would INSERT on a miss, which mutates (and can rehash) the map from
/// whichever thread happens to ask. Callers must handle the -1.
static int LookUp(const std::unordered_map<std::string, int> & map, const std::string & key){
  auto it = map.find(key);
  return ( it == map.end() ) ? -1 : it->second;
}

int Digitizer2Gen::FindIndex(const Reg &para){
  switch (para.GetType() ){
    case TYPE::CH: return LookUp(chMap, para.GetPara());
    case TYPE::DIG: return LookUp(boardMap, para.GetPara());
    case TYPE::VGA: return 0;
    case TYPE::LVDS: return LookUp(LVDSMap, para.GetPara());
    case TYPE::GROUP : return 0;
  }
  return -1;
}

int Digitizer2Gen::ReadRaw(const char * parameter, std::string & out, bool verbose){
  if( !isConnected ){ out = "not connected"; return CAEN_FELib_GenericError; }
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
    out = std::to_string(atoi(retValue) * 4);
  }else{
    out = retValue;
  }
  return CAEN_FELib_Success;
}

std::string Digitizer2Gen::ReadValue(const char * parameter, bool verbose){
  std::string ans;
  ReadRaw(parameter, ans, verbose);
  return ans;
}

std::string Digitizer2Gen::ReadValue(const Reg &para, int ch_index,  bool verbose){
  std::string ans;
  /// A failed read returns the error text to the caller, but it must never land in the cache:
  /// the panels would show it and the per-run settings file would record it as the setting.
  if( ReadRaw(para.GetFullPara(ch_index, nChannels).c_str(), ans, verbose) != CAEN_FELib_Success ) return ans;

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
  

  return ans;
}

std::string Digitizer2Gen::ClampToRange(const char * parameter, std::string value){
  const char * parName = strrchr(parameter, '/');
  if( parName ) parName++; else parName = parameter;

  /// The name->index maps exist for exactly this. Scanning the table with string compares was a
  /// second, divergent way of finding a parameter, and it ran on every write.
  const bool isCh = strstr(parameter, "/ch/") != nullptr;
  const std::unordered_map<std::string, int> & map = isCh ? chMap : boardMap;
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
  long long val    = atoll(value.c_str());
  if( val < minVal ) val = minVal;
  if( val > maxVal ) val = maxVal;
  if( step > 0 ) val = ((val - minVal + step/2) / step) * step + minVal;
  return std::to_string(val);
}

bool Digitizer2Gen::WriteValue(const char * parameter, std::string value, bool verbose){
  return SendToBoard(parameter, ClampToRange(parameter, value), verbose);
}

/// The board write itself, for a value already clamped to the parameter's range and step.
bool Digitizer2Gen::SendToBoard(const char * parameter, std::string value, bool verbose){
  if( !isConnected ) return false;
  if( verbose) printf(" WriteValue|%d|%-45s|%s|\n", serialNumber, parameter, value.c_str());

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

/// Does the board's readback mean the same setting as what was written? The board does not echo
/// our text: it may print a number in another format ("50" vs "50.000000", "0xFF" vs "255"),
/// reorder or respace a multi-select ("TrgIn | SwTrg" vs "SwTrg|TrgIn"), change case, or round a
/// float to its hardware step. Compare by meaning, per answer type.
static bool SameSetting(const Reg & para, const std::string & wrote, const std::string & back){
  auto parseNum = [](const std::string & s, double & out) {
    char * end = nullptr;
    out = strtod(s.c_str(), &end);
    return end != s.c_str();
  };
  auto parseInt = [](const std::string & s, unsigned long long & out) {
    char * end = nullptr;
    out = strtoull(s.c_str(), &end, 0); // base 0: accepts 0x.. hex and decimal
    return end != s.c_str() && *end == '\0';
  };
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

  switch( para.GetAnswerType() ){
    case ANSTYPE::INTEGER:
    case ANSTYPE::FLOAT: {
      double w, b;
      if( !parseNum(wrote, w) || !parseNum(back, b) ) return wrote == back;
      /// An INTEGER register can read back at the board's own resolution: DCOffset written as 50
      /// reads 50.001. It matches if it rounds to what was written.
      if( para.GetAnswerType() == ANSTYPE::INTEGER ) return std::llround(w) == std::llround(b);
      /// A FLOAT register is rounded by the board to its step (e.g. 74.074 ps): accept anything
      /// within half a step.
      double tol = 1e-6 * std::max(1.0, std::fabs(w));
      if( para.GetAnswers().size() >= 3 ){
        tol = std::max(tol, std::fabs(atof(para.GetAnswers()[2].first.c_str())) / 2 + 1e-9);
      }
      return std::fabs(w - b) <= tol;
    }
    case ANSTYPE::BYTE:
    case ANSTYPE::BINARY: {
      unsigned long long w, b;
      if( parseInt(wrote, w) && parseInt(back, b) ) return w == b;
      return normalize(wrote) == normalize(back);
    }
    default:
      return normalize(wrote) == normalize(back);
  }
}

Digitizer2Gen::ChangeLogger Digitizer2Gen::changeLogger;

/// How many indices a -1 covers for this parameter type (0 = a board setting, no index).
static int IndexCount(const Reg & para, int nChannels){
  switch( para.GetType() ){
    case TYPE::CH   : return nChannels;
    case TYPE::VGA  : case TYPE::LVDS : return 4;
    case TYPE::GROUP: return MaxNumberOfGroup;
    default         : return 0;
  }
}

std::string Digitizer2Gen::WhereText(const Reg & para, int ch_index) const {
  std::string name;
  switch( para.GetType() ){
    case TYPE::CH   : name = "CH";    break;
    case TYPE::VGA  : name = "VGA";   break;
    case TYPE::LVDS : name = "LVDS";  break;
    case TYPE::GROUP: name = "Group"; break;
    default         : return "";
  }
  return name + ":" + (ch_index < 0 ? std::string("All") : std::to_string(ch_index));
}

std::string Digitizer2Gen::MemoryValueText(const Reg & para, int ch_index){
  const int n = IndexCount(para, nChannels);
  if( n == 0 || ch_index >= 0 ) return GetSettingValueFromMemory(para, ch_index < 0 ? 0 : ch_index);
  const std::string first = GetSettingValueFromMemory(para, 0);
  for( int i = 1; i < n; i++ ){
    if( GetSettingValueFromMemory(para, i) != first ) return "(mixed)";
  }
  return first;
}

/// Every setting memory holds that can be written (read-only ones such as temperatures are left
/// out, they change by themselves), in a fixed order so two snapshots compare entry by entry.
std::vector<Digitizer2Gen::SnapEntry> Digitizer2Gen::SnapshotSettings(){
  std::vector<SnapEntry> snap;
  for( const Reg & r : boardSettings ){
    if( r.ReadWrite() == RW::ReadOnly ) continue;
    snap.push_back({ &r, -1, r.GetValue() });
  }
  for( int i = 0; i < 4; i++ ){
    if( VGASetting[i].ReadWrite() != RW::ReadOnly ) snap.push_back({ &VGASetting[i], i, VGASetting[i].GetValue() });
    for( const Reg & r : LVDSSettings[i] ){
      if( r.ReadWrite() != RW::ReadOnly ) snap.push_back({ &r, i, r.GetValue() });
    }
  }
  for( int i = 0; i < MaxNumberOfGroup; i++ ){
    if( InputDelay[i].ReadWrite() != RW::ReadOnly ) snap.push_back({ &InputDelay[i], i, InputDelay[i].GetValue() });
  }
  for( int i = 0; i < (int) chSettingTable.size(); i++ ){
    if( chSettingTable[i].ReadWrite() == RW::ReadOnly ) continue;
    for( int ch = 0; ch < nChannels && ch < MaxNumberOfChannel; ch++ ){
      if( i < (int) chValue[ch].size() ) snap.push_back({ &chSettingTable[i], ch, chValue[ch][i] });
    }
  }
  return snap;
}

void Digitizer2Gen::BeginChangeGroup(const std::string & title){
  if( !changeLogger ) return;
  if( groupDepth++ > 0 ) return;   // nested: the outer group covers it
  groupTitle = title;
  groupBefore = SnapshotSettings();
  groupFailures.clear();
}

void Digitizer2Gen::EndChangeGroup(){
  if( groupDepth == 0 ) return;
  if( --groupDepth > 0 ) return;

  /// The differences, one per setting and index...
  struct Diff { const Reg * reg; int index; std::string oldV, newV; };
  std::vector<Diff> diffs;
  const std::vector<SnapEntry> after = SnapshotSettings();
  if( after.size() == groupBefore.size() ){
    for( size_t i = 0; i < after.size(); i++ ){
      const SnapEntry & b = groupBefore[i];
      const SnapEntry & a = after[i];
      if( SameSettingValue(b.value, a.value, a.reg->GetAnswers().size() >= 3 ? std::fabs(atof(a.reg->GetAnswers()[2].first.c_str())) : 0) ) continue;
      /// a write-only setting holds nothing until it is first written; that is not a change to show
      if( b.value.empty() && a.reg->ReadWrite() == RW::WriteOnly ) continue;
      diffs.push_back({ a.reg, a.index, b.value, a.value });
    }
  }

  /// ...then merged: the same setting with the same old -> new on several channels is one line,
  /// "CH:All" or "CH:1-3,7" (the snapshot lists a setting's channels next to each other)
  std::vector<SettingChange> changes;
  for( size_t i = 0; i < diffs.size(); ){
    const Diff & first = diffs[i];
    std::vector<int> idx = { first.index };
    size_t j = i + 1;
    while( first.index >= 0 && j < diffs.size() && diffs[j].reg == first.reg
           && diffs[j].oldV == first.oldV && diffs[j].newV == first.newV ){
      idx.push_back(diffs[j].index);
      j++;
    }
    std::string where = WhereText(*first.reg, first.index);
    if( idx.size() > 1 ){
      std::string list;
      if( (int) idx.size() == IndexCount(*first.reg, nChannels) ){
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

  if( changeLogger ) changeLogger(serialNumber, groupTitle, changes);
}

/// WriteValueImpl plus the change log: the old value is taken from memory before the write, the
/// new one after (memory then holds what the board took). Nothing is reported if nothing changed.
bool Digitizer2Gen::WriteValue(const Reg &para, std::string value, int ch_index){
  if( !changeLogger ) return WriteValueImpl(para, value, ch_index);

  const std::string oldValue = MemoryValueText(para, ch_index);
  const bool ok = WriteValueImpl(para, value, ch_index);
  const std::string newValue = MemoryValueText(para, ch_index);

  if( ok && SameSetting(para, oldValue, newValue) ) return ok;

  SettingChange c{ para.GetPara(), WhereText(para, ch_index), oldValue, ok ? newValue : value, ok, ok ? "" : lastWriteError };
  if( groupDepth > 0 ){
    if( !ok ) groupFailures.push_back(c);   // the successes show up in the group's comparison
  }else{
    changeLogger(serialNumber, "", { c });
  }
  return ok;
}

bool Digitizer2Gen::WriteValueImpl(const Reg &para, std::string value, int ch_index){
  lastWriteError.clear();
  /// The board refuses some parameters while acquiring (PulsePolarity, the filter times, ...).
  /// Refuse here instead, without touching the board, and say why.
  if( !CanWriteNow(para) ){
    lastWriteError = "cannot be changed while acquisition is running";
    printf("WriteRefused|%d|%s| %s\n", serialNumber, para.GetPara().c_str(), lastWriteError.c_str());
    return false;
  }
  const std::string fullPara = para.GetFullPara(ch_index, nChannels);
  /// Clamp once, here, so the read-back check and the cache use exactly what is sent.
  value = ClampToRange(fullPara.c_str(), value);
  if( SendToBoard(fullPara.c_str(), value) || isDummy){
    /// Verify on the board, not on faith: SetValue can succeed while the firmware stores a
    /// clamped or different value. ReadValue() caches the REAL value, so the panels and the
    /// per-run SaveSettingsToFile snapshot tell the truth either way; a mismatch fails the
    /// write so the caller's "done" branch does not fire. WriteOnly registers are skipped.
    /// Range paths (/ch/0..N/, /vga/0..3/, ...) are write-only on the board (reading one returns
    /// "Command error"), so a write to all of them is verified one index at a time.
    if( !isDummy && para.ReadWrite() != WriteOnly ){
      auto verify = [&](int idx) {
        std::string back = ReadValue(para, idx);
        bool same = SameSetting(para, value, back);
        if( !same ){
          printf("ReadbackMismatch|%d|%-45s| wrote %s, board has %s\n",
                 serialNumber, para.GetFullPara(idx, nChannels).c_str(),
                 value.c_str(), back.c_str());
          if( lastWriteError.empty() ) lastWriteError = "board has " + back + " (wrote " + value + ")";
        }
        return same;
      };
      int nIndex = 0; // how many indices a -1 covers; 0 = not a range path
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

        }break;
        
        case TYPE::VGA : {
          /// Bounded like the CH case above: VGASetting is 4 long and ch_index defaults to -1.
          if( ch_index < 0 || ch_index >= 4 ) break;
          VGASetting[ch_index].SetValue(value);

        }break;

        case TYPE::DIG : {
          if( index >= (int) boardSettings.size() ) break;
          boardSettings[index].SetValue(value);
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
        }break;

      }
    }
    return true;
  }else{
    lastWriteError = isConnected ? "board rejected the write" : "digitizer not connected";
    return false;
  }
}

/// The run flag lives on the board's own table entry for the parameter; the Reg a caller passes
/// is usually a global PHA::/PSD:: definition, which only carries the name and type.
bool Digitizer2Gen::IsSetInRun(const Reg &para) const {
  switch( para.GetType() ){
    case TYPE::CH : {
      const int i = LookUp(chMap, para.GetPara());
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
  /// ~0.2 ms each: FELib answers attributes from its local copy of the device tree.
  auto readFlag = [&](Reg & reg, int index){
    char v[32] = {0};
    const std::string path = reg.GetFullPara(index, nChannels) + "/setinrun";
    reg.SetSetInRun( CAEN_FELib_GetValue(handle, path.c_str(), v) == CAEN_FELib_Success
                     && std::string(v) == "true" );
  };
  for( auto & reg : boardSettings ) readFlag(reg, -1);
  for( auto & reg : chSettingTable ) readFlag(reg, 0);
  for( int i = 0; i < 4; i++ ){
    readFlag(VGASetting[i], i);
    for( auto & reg : LVDSSettings[i] ) readFlag(reg, i);
  }
  for( int i = 0; i < MaxNumberOfGroup; i++ ) readFlag(InputDelay[i], i);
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
  

  int ret = CAEN_FELib_Open(url, &handle);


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
  ResolveModelSensors();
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

  if( FPGAType == DPPType::PHA || FPGAType == DPPType::PSD ) {

    printf("========== defining setting arrays for %s \n", FPGAType.c_str());
    SetFirmwareTables(FPGAType == DPPType::PSD);

  }else{
    printf(" DPP Type %s is not supported.\n", FPGAType.c_str());
    /// A firmware this software cannot decode must never count as connected (audit #12):
    /// close now so IsConnected() is false and the caller treats it as a dummy. The flag is
    /// forced even if CAEN_FELib_Close failed -- an unsupported board listed as a real one
    /// is the bug; the leaked handle at worst costs one session, the destructor skips it.
    CloseDigitizer();
    isConnected = false;
    return -303;
  }

  AdjustParameterRanges();
  ReadSetInRunFlags();
  ReadAllSettings();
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

//########################################### Adjust parameter ranges for model/firmware
void Digitizer2Gen::AdjustParameterRanges(){

  printf("Digitizer2Gen::%s | Model=%s, FPGA=%s\n", __func__, ModelName.c_str(), FPGAType.c_str());

  // Helper to update a channel parameter's answers (min/max/step for INTEGER, or value list for COMBOX)
  /// One table, so one write -- this used to loop over nChannels setting the same answer list 64
  /// times, and it skipped the channels above nChannels, which is where the stale-range half of
  /// the old per-channel-table bug came from.
  auto updateChParam = [&](const std::string & paraName, std::vector<std::pair<std::string,std::string>> newAnswers){
    const int idx = LookUp(chMap, paraName);
    if( idx < 0 || idx >= (int) chSettingTable.size() ) return;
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
void Digitizer2Gen::StartACQ(){
  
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
  uint64_t ep_folder_handle = 0;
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



  /// Reused, not re-created: the scalar poller reads hit->dataType from another thread, and
  /// SetDataType() is now re-callable without reallocating (Hit.h).
  if( hit == NULL ) hit = new Hit();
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

  if( FPGAType == DPPType::PHA ) ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppha/stats", &stat_handle);
  if( FPGAType == DPPType::PSD ) ret  = CAEN_FELib_GetHandle(handle, "/endpoint/dpppsd/stats", &stat_handle);
  ret |= CAEN_FELib_SetReadDataFormat(stat_handle, 
    " [ \
        { \"name\": \"REAL_TIME_NS\",    \"type\": \"U64\", \"dim\": 1 }, \
        { \"name\": \"DEAD_TIME_NS\",    \"type\": \"U64\", \"dim\": 1 }, \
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

  /// SelfTrgRate is the one field the statistics endpoint does not carry, so it is read per
  /// channel either way. It sits above the Raw early-out because the scalar panel has always read
  /// it live on the Raw path too, and it lands in chValue, not in the four arrays below.
  for( int ch = 0; ch < nChannels && ch < MaxNumberOfChannel; ch++) ReadValue( PHA::CH::SelfTrgRate, ch);

  /// Under Raw, ReadData() on the DAQ thread already fills realTime/deadTime/
  /// triggerCount/savedEventCount from the decoder's time-counter events. Reading the stats
  /// endpoint here, from the GUI timer thread, would write the same four arrays concurrently --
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
        triggerCount,
        savedEventCount
      );

  if (ret != CAEN_FELib_Success) ErrorMsg("Read Statistics", ret);

  return ret; // the status of the stat read; the ReadValue calls above no longer clobber it
}

int Digitizer2Gen::ReadData(){

  /// Above the FPGAType guard, because that guard does NOT stop a dummy: SetDummy() sets
  /// FPGAType to DPP_PHA, so a dummy falls straight through to hit->dataType below — and hit is
  /// null for a dummy, since only SetDataFormat() allocates it and that returns early when the
  /// CAEN handle is 0. Stop rather than Timeout: ReadDataThread::run() has no sleep of its own,
  /// so every other code loops straight back in and spins a core.
  stopRunSeen = false;   // per call; set below when this call's Raw blob carries the Stop Run event
  if( isDummy || hit == NULL ) return CAEN_FELib_Stop;

  /// Safety net, kept on purpose: OpenDigitizer() closes unsupported firmware, so hit stays NULL and
  /// the line above already returns. This catches a future path that skips that.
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


    }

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

  }else if( hit->dataType == DataFormat::Raw){

    ret = CAEN_FELib_ReadData(ep_handle, 100, hit->data, &hit->dataSize, &hit->n_events);

    if( ret == CAEN_FELib_Success && hit->dataSize > 0 ){
      rawDecoder.LoadBlob(hit->data, hit->dataSize, isPSD);
      stopRunSeen = rawDecoder.SawStopRun();

      // Decode all hits and push to ring buffers (waveform samples are skipped). Read in place.
      for( const RawDecoder::DecodedHit & decoded : rawDecoder.Hits() ){
        if( decoded.channel < nChannels ){
          ringBuffer[decoded.channel].push({decoded.energy, decoded.energy_short});
          /// Both timestamps are raw here (RawDecoder.h:16-17), so apply the same scaling the DPP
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
      /// The decoder hands over raw ticks; realTime/deadTime are ns everywhere else (the
      /// stats endpoint's *_NS fields). Unscaled, every Raw-mode rate built on realTime read
      /// tick2ns times too high and the elog <Realtime> tick2ns times too short.
      for( const auto& su : rawDecoder.GetStatUpdates() ){
        if( su.channel < nChannels ){
          const uint64_t rtNs = su.realTime * tick2ns;
          const uint64_t dtNs = su.deadTime * tick2ns;
          realTime[su.channel]       = rtNs;
          deadTime[su.channel]       = dtNs;
          triggerCount[su.channel]   = su.triggerCount;
          savedEventCount[su.channel] = su.savedEventCount;
        }
      }
    }

  }else{
    return CAEN_FELib_UNKNOWN;
  }

  if( ret != CAEN_FELib_Success) {
    return ret;
  }

  /// Software trace capacity belt (audit #11): CAEN_FELib_ReadData wrote WAVEFORM_SIZE samples
  /// into hit's arrays above, so sizing MaxTraceLenght >= any record the parameter table allows
  /// is the real defense; this only stops an over-long length (unknown/faster board, a third
  /// party reprogramming the record length mid-run) from propagating into the trace-ring memcpy
  /// and the .sol writes below as out-of-bounds reads. Truncated trace, not heap corruption.
  if( hit->traceLenght > (size_t)MaxTraceLenght ) hit->traceLenght = MaxTraceLenght;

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

  //======== fill trace ring buffer for scope, only while the scope is running; see fillTraceRing
  if( hit->hasTrace && fillTraceRing.load(std::memory_order_relaxed) ){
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
  const char * ext = (hit && hit->dataType == DataFormat::Raw) ? "raw" : "sol";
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

  if( outFileSize > MaxOutFileSize ){
    FinishedOutFilesSize += ftell(outFile);
    CloseOutFile();
    outFileIndex ++;
    const char * ext = (hit && hit->dataType == DataFormat::Raw) ? "raw" : "sol";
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

Digitizer2Gen::StatEvents Digitizer2Gen::EnsureStatEvents(){
  if( isDummy || !isConnected ) return StatEvents::On;
  if( ReadValue(PHA::DIG::EnableStatisticEvents) == "True" ) return StatEvents::On;
  if( !CanWriteNow(PHA::DIG::EnableStatisticEvents) ) return StatEvents::BlockedByRun;
  return WriteValue(PHA::DIG::EnableStatisticEvents, "True") ? StatEvents::TurnedOn : StatEvents::Failed;
}

void Digitizer2Gen::ProgramBoard(){
  /// Safety net, kept on purpose: the panel's button is off for unconnected boards and every write
  /// checks again, but ProgramBoard() is public and does many writes.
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
  WriteValue(PHA::DIG::EnableStatisticEvents, "True"); // the board statistics need it, every format (EnsureStatEvents)
  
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

/// Model -> sensor complement. One rule, one place. Everything else about a model stays where it
/// is; this is deliberately only the environment sensors, which is where the duplication was.
void Digitizer2Gen::ResolveModelSensors(){
  /// Measured on the test station: a VX2745 answers TempSensADC0 through TempSensADC7.
  /// The other models are carried over from the exclusion lists this replaces, which agreed that
  /// only ADC0 is present -- unverified, no such board here.
  nTempSensADC = ( ModelName == "VX2745" ) ? 8 : 1;
}

bool Digitizer2Gen::IsSensorReadable(const Reg & para) const {
  const std::string & name = para.GetPara();

  for( int i = nTempSensADC; i < (int) PHA::DIG::TempSensADC.size(); i++ ){
    if( name == PHA::DIG::TempSensADC[i].GetPara() ) return false;
  }

  /// VX2740 only. A VX2745 returns CAEN_FELib error -6 for both, confirmed on hardware, which is
  /// what the "(not readable)" in the original comment meant.
  if( name == PHA::DIG::FreqSensCore.GetPara() ||
      name == PHA::DIG::DutyCycleSensDCDC.GetPara() ) return ModelName == "VX2740";

  return true;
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

    /// Same sensor rule as the save loop -- see IsSensorReadable. This site used to
    /// carry its own, and it was the broken one: "ModelName == VX2740 && para != TempSensADC0"
    /// without the ReadOnly qualifier its twin in SaveSettingsToFile has, so on a VX2740 this
    /// loop skipped EVERY board setting and left the whole board cache empty.
    if( !IsSensorReadable(boardSettings[i]) ) continue;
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
    }
  }

  for(int ch = 0; ch < nChannels && ch < MaxNumberOfChannel ; ch++ ){
    for( int i = 0; i < (int) chSettingTable.size(); i++){
      if( chSettingTable[i].ReadWrite() == RW::WriteOnly) continue;
      if( ModelName != "VX2730" && chSettingTable[i].GetPara() == PSD::CH::ChGain.GetPara()) continue;
      ReadValue(chSettingTable[i], ch);
    }
  }

}

int Digitizer2Gen::SaveSettingsToFile(const char * saveFileName, bool setReadOnly){
  if( saveFileName != NULL) settingFileName = saveFileName;

  /// The file's id column encodes a channel setting as ch*100 + index, with 7000 reserved for the
  /// start of the LVDS block. That leaves two ceilings, and the reader cannot detect either one:
  /// past them the decoded (ch, index) pair is self-consistent, just wrong, so a violated file
  /// loads silently into the wrong channel. Neither is reachable on today's hardware -- 64
  /// channels and 61 PSD settings -- but there is no headroom to speak of, so fail here rather
  /// than write a file that will misroute.
  ///
  /// This is a stopgap. The real fix is a wider id field, which is a file-format change.
  if( nChannels * 100 >= 7000 ){
    printf("%s : %d channels needs ids up to %d, which collides with the LVDS block at 7000. "
           "Not saving.\n", __func__, nChannels, nChannels * 100);
    return -1;
  }
  if( chSettingTable.size() > 100 ){
    printf("%s : %zu channel settings does not fit the 100-per-channel id range; channel ids "
           "would overlap. Not saving.\n", __func__, chSettingTable.size());
    return -1;
  }

  int totCount = 0;
  int count = 0;
  FILE * saveFile = fopen(settingFileName.c_str(), "w");
  if( saveFile ){
    for(int i = 0; i < (int) boardSettings.size(); i++){
      if( boardSettings[i].ReadWrite() == RW::WriteOnly) continue;

      //--- exclude Gateway
      if( boardSettings[i].GetPara() == PHA::DIG::Gateway.GetPara()) continue;

      /// Same sensor rule as the read loop -- see IsSensorReadable. The three lists
      /// this replaces disagreed with each other; this site's third clause, "on a VX2740 no
      /// read-only setting but TempSensADC0", also swallowed FreqSensCore and DutyCycleSensDCDC,
      /// which its own clause above exists to keep. Both are ReadOnly, so on a VX2740 they were
      /// never saved at all -- the two clauses cancelled.
      if( !IsSensorReadable(boardSettings[i]) ) continue;

      /// Counted only once the setting is known to be one we mean to write, so that totCount and
      /// count differ in exactly one case: the empty value below, which is what the
      /// count != totCount check at the end of this function reports. The channel loop further
      /// down already has this shape.
      totCount ++;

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
      for(int ch = 0; ch < nChannels && ch < MaxNumberOfChannel ; ch++ ){
        if( chSettingTable[i].ReadWrite() == RW::WriteOnly) continue;
        //--- exclude ChGain for non-VX2730 (not readable)
        if( ModelName != "VX2730" && chSettingTable[i].GetPara() == PSD::CH::ChGain.GetPara()) {
          continue;
        }
        totCount ++;
        if( chValue[ch][i] == "") {
          printf("[%i] No value for %s , ch-%02d\n", i, chSettingTable[i].GetPara().c_str(), ch);
          continue;
        }
        fprintf(saveFile, "%-45s!%d!%4d!%s\n", chSettingTable[i].GetFullPara(ch, nChannels).c_str(),
                                               chSettingTable[i].ReadWrite(),
                                               ch*100 + i,
                                               chValue[ch][i].c_str());
        count ++;
      }
    }

    /// A failed fprintf leaves a truncated settings file that LoadSettingsFromFile()
    /// would read back as valid. Report it and do not treat the file as complete.
    if( ferror(saveFile) ){
      printf("SaveSettingsToFile: write error on '%s'\n", settingFileName.c_str());
      fclose(saveFile);
      return -1;
    }

    if( fclose(saveFile) != 0 ){
      printf("SaveSettingsToFile: close error on '%s'\n", settingFileName.c_str());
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

    return 1;
  }

  return 0;
}

int Digitizer2Gen::ReadAndSaveSettingsToFile(const char *saveFileName){
  ReadAllSettings();
  return SaveSettingsToFile(saveFileName);
}

/// VGA settings exist only on a VX2745 running PHA (as the setting file is written).
static bool FitsVGA(const std::string & model, const std::string & fpga){ return model == "VX2745" && fpga == DPPType::PHA; }

std::string Digitizer2Gen::CachedValueForId(int id, bool * known) const {
  if( known ) *known = true;
  if( id >= 0 && id < 7000 ){
    const int ch = id / 100, index = id % 100;
    if( ch < nChannels && ch < MaxNumberOfChannel && index < (int) chValue[ch].size() ) return chValue[ch][index];
  }else if( id >= 7000 && id < 8000 ){
    const int index = (id - 7000) % 4, i = (id - 7000) / 4;
    if( i < (int) LVDSSettings[index].size() ) return LVDSSettings[index][i].GetValue();
  }else if( id >= 8000 && id < 9000 ){
    if( id - 8000 < (int) boardSettings.size() ) return boardSettings[id - 8000].GetValue();
  }else if( id >= 9000 && id < 9050 ){
    if( id - 9000 < 4 && FitsVGA(ModelName, FPGAType) ) return VGASetting[id - 9000].GetValue();
  }else if( id >= 9050 ){
    if( CupVer >= 2023091800 && ModelName != "VX2730" && id - 9050 < 16 ) return InputDelay[id - 9050].GetValue();
  }
  if( known ) *known = false;
  return "";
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
      /// Trim the ends only: a value like "SwTrg | TestPulse" keeps its inner spaces.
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
    if( count < 4 ) continue;                     // not a setting line
    sl.rw = atoi(rwStr.c_str());
    sl.id = idStr.empty() ? -1 : atoi(idStr.c_str());
    lines.push_back(sl);
  }
  fclose(f);
  return true;
}

double Digitizer2Gen::StepForId(int id) const {
  const Reg * r = nullptr;
  if( id >= 0 && id < 7000 ){ const int index = id % 100; if( index < (int) chSettingTable.size() ) r = &chSettingTable[index]; }
  else if( id >= 7000 && id < 8000 ){ const int index = (id - 7000) % 4, i = (id - 7000) / 4; if( i < (int) LVDSSettings[index].size() ) r = &LVDSSettings[index][i]; }
  else if( id >= 8000 && id < 9000 ){ if( id - 8000 < (int) boardSettings.size() ) r = &boardSettings[id - 8000]; }
  else if( id >= 9000 && id < 9050 ){ if( id - 9000 < 4 ) r = &VGASetting[id - 9000]; }
  else if( id >= 9050 ){ if( id - 9050 < 16 ) r = &InputDelay[id - 9050]; }
  if( r == nullptr ) return 0;
  const ANSTYPE t = r->GetAnswerType();
  if( (t != ANSTYPE::INTEGER && t != ANSTYPE::FLOAT) || r->GetAnswers().size() < 3 ) return 0;
  return atof(r->GetAnswers()[2].first.c_str());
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
    const double tol = std::max( step > 0 ? 0.5 * step * (1 - 1e-9) : 0.0, 1e-9 + 1e-7 * std::max(std::fabs(dx), std::fabs(dy)) );
    return std::fabs(dx - dy) <= tol;
  }
  /// source lists: "TrgIn | SwTrg" == "SwTrg|TrgIn"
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

std::vector<Digitizer2Gen::SettingDiff> Digitizer2Gen::DiffWithSettings(const std::vector<SettingLine> & lines) const {
  std::vector<SettingDiff> diffs;
  for( const SettingLine & l : lines ){
    if( l.rw != RW::ReadWrite || l.id < 0 ) continue;
    bool known = false;
    const std::string cur = CachedValueForId(l.id, &known);
    if( !known || SameSettingValue(cur, l.value, StepForId(l.id)) ) continue;
    diffs.push_back({ l.para, cur, l.value });
  }
  return diffs;
}

int Digitizer2Gen::ApplySettings(const std::vector<SettingLine> & lines, int * nWritten){
  int nW = 0, nFail = 0;
  for( const SettingDiff & d : DiffWithSettings(lines) ){
    nW ++;
    if( !WriteValue(d.para.c_str(), d.fileValue, false) ){
      nFail ++;
      printf("ApplySettings|%d| REFUSED %s = %s\n", serialNumber, d.para.c_str(), d.fileValue.c_str());
    }
  }
  /// The raw writes do not read back: re-read so memory holds what the board actually took.
  if( nW > 0 && isConnected ) ReadAllSettings();
  if( nWritten ) *nWritten = nW;
  return nFail;
}

bool Digitizer2Gen::LoadSettingsFromFile(const char * loadFileName){

  if( loadFileName != NULL) settingFileName = loadFileName;

  std::vector<SettingLine> lines;
  if( !ReadSettingsFile(settingFileName.c_str(), lines) ){
    printf("Fail to opened %s\n", settingFileName.c_str());
    return false;
  }
  printf("Opened %s\n", settingFileName.c_str());

  /// Not connected (a dummy): nothing to write; show the file's values.
  if( !isConnected ){
    for( const SettingLine & l : lines ){
      bool known = false;
      CachedValueForId(l.id, &known);
      if( !known ) continue;
      const int id = l.id;
      if( id < 7000 ) chValue[id / 100][id % 100] = l.value;
      else if( id < 8000 ) LVDSSettings[(id - 7000) % 4][(id - 7000) / 4].SetValue(l.value.c_str());
      else if( id < 9000 ) boardSettings[id - 8000].SetValue(l.value.c_str());
      else if( id < 9050 ) VGASetting[id - 9000].SetValue(l.value.c_str());
      else InputDelay[id - 9050].SetValue(l.value.c_str());
    }
    return true;
  }

  /// Connected: memory equals the board, so only the entries that differ need writing.
  int nWritten = 0;
  const int nFail = ApplySettings(lines, &nWritten);
  printf("LoadSettingsFromFile|%d| %d setting(s) differed from the board and were written -- '%s'\n",
         serialNumber, nWritten, settingFileName.c_str());
  /// Any rejected write fails the load; the console names them.
  if( nFail > 0 ){
    printf("LoadSettingsFromFile|%d| %d write(s) REJECTED by the board -- '%s'\n",
           serialNumber, nFail, settingFileName.c_str());
    return false;
  }
  return true;
}

/// Every index is bounded here. The arrays have very different lengths -- chValue[64],
/// VGASetting[4], LVDSSettings[4], InputDelay[16] -- and ch_index reaches this from panel code and
/// from a user-supplied Mapping.h, so a channel number landing on the VGA or LVDS case walks off
/// the end of a Reg array and reads std::strings out of unrelated memory. Same guard style as
/// GetChSettingByName() below.
std::string Digitizer2Gen::GetSettingValueFromMemory(const Reg &para, unsigned int ch_index) {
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
