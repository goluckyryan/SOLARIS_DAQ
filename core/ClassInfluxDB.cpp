#include "ClassInfluxDB.h"

#include <regex>
#include <sstream>

InfluxDB::InfluxDB(){
  curl = curl_easy_init();  
  databaseIP = "";
  respondCode = 0;
  respond = CURLE_FAILED_INIT;   /// nothing sent yet: IsWriteOK() is false until a write succeeds
  dataPoints = "";
  headers = nullptr;
  influxVersionStr = "";
  influxVersion = -1;
  token = "";
  connectionOK = false;
}

InfluxDB::InfluxDB(std::string url, bool verbose){
  curl = curl_easy_init();  
  if( verbose) curl_easy_setopt(curl, CURLOPT_VERBOSE, 1);
  SetURL(url);
  respondCode = 0;
  respond = CURLE_FAILED_INIT;   /// nothing sent yet: IsWriteOK() is false until a write succeeds
  dataPoints = "";
  headers = nullptr;
  influxVersionStr = "";
  influxVersion = -1;
  token = "";
  connectionOK = false;
}

InfluxDB::~InfluxDB(){
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
}

void InfluxDB::SetURL(std::string url){
  // check the last char of url is "/"
  if( url.empty() ){          // std::string::back() on an empty string is undefined
    this->databaseIP = "";
  }else if( url.back() != '/') {
    this->databaseIP = url + "/";
  }else{
    this->databaseIP = url;
  }
}

void InfluxDB::SetToken(std::string token){
  this->token = token;
  /// Rebuild rather than append: calling this twice on one object would otherwise send Accept and
  /// Authorization twice, with the stale token still in the list.
  if( headers ){
    curl_slist_free_all(headers);
    headers = nullptr;
  }
  headers = curl_slist_append(headers, "Accept: application/csv");
  if( !token.empty() ) headers = curl_slist_append(headers, ("Authorization: Token " + token).c_str());
}

bool InfluxDB::TestingConnection(bool debug){
  CheckInfluxVersion(debug);
  if( respond != CURLE_OK ) return false;
  connectionOK = true;
  return true;
}

std::string InfluxDB::CheckInfluxVersion(bool debug){
  influxVersionStr = "";
  influxVersion = -1;

  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP   + "ping").c_str());
  /// A plain GET: after a WriteData() the handle is still set to POST the data buffer.
  curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  /// The token, if set: InfluxDB 3 answers /ping without it with 401 and no version header.
  /// 1.x and 2.x answer either way.
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HEADER, 1L);

  /// The reply lands in the respondStr MEMBER, bound by Execute() -- see the note there.

  Execute();

  if( respond != CURLE_OK) return "CURL Error.";

  if( debug) printf("%s\n", respondStr.c_str());

  /// Header names are case-insensitive: 1.x/2.x send "X-Influxdb-Version: v2.8.0",
  /// 3.x sends "x-influxdb-version: 3.6.0".
  static const std::regex pattern(R"(x-influxdb-version:[ \t]*([^\r\n]*))", std::regex::icase);
  std::smatch match;

  if (regex_search(respondStr, match, pattern)) {
    influxVersionStr = match[1];
    /// the major version is the first number, with or without a leading "v"
    size_t digit = influxVersionStr.find_first_of("0123456789");
    if( digit != std::string::npos ) influxVersion = atoi(influxVersionStr.c_str() + digit);
  }

  return respondStr;

}

std::string InfluxDB::CheckDatabases(){
  if( ! connectionOK ) return "no connection. try TestConnection() again.";
  if( influxVersion >= 2 && token.empty() ) return "token no provided, abort.";

  if( influxVersion >= 3 ){
    /// InfluxDB 3 (3.6) drops the connection on "SHOW DATABASES" through the v1 /query endpoint.
    /// Its own API gives the list as CSV: a header line "iox::database", then one name per line.
    databaseList.clear();
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HEADER, 0L);
    curl_easy_setopt(curl, CURLOPT_URL, (databaseIP + "api/v3/configure/database?format=csv").c_str());
    Execute();
    if( respond != CURLE_OK ) return "CURL Error.";
    if( respondCode < 200 || respondCode >= 300 ) return respondStr;

    std::istringstream iss(respondStr);
    std::string line;
    bool isHeader = true;
    while( std::getline(iss, line) ){
      if( !line.empty() && line.back() == '\r' ) line.pop_back();
      if( isHeader ){ isHeader = false; continue; }
      std::string name = line.substr(0, line.find(','));
      if( !name.empty() ) databaseList.push_back(name);
    }
    return respondStr;
  }

  curl_easy_setopt(curl, CURLOPT_POST, 1);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HEADER, 0);
  
  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP   + "query").c_str());
  
  std::string postFields="q=Show databases";
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postFields.length()));
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postFields.c_str());
  
  /// The reply lands in the respondStr MEMBER, bound by Execute() -- see the note there.
  
  Execute();
  
  //printf("|%s|\n", respondStr.c_str());

  if( respond != CURLE_OK) return "CURL Error.";

  databaseList.clear();

  // Split the input string into lines
  std::istringstream iss(respondStr);
  std::vector<std::string> lines;
  std::string line;
  // printf("==== InfluxDB::CheckDatabases()\n");
  while (std::getline(iss, line)) {
    // printf("%s\n", line.c_str());
    lines.push_back(line);
  }

  // Extract the third column from each line and store it in a vector
  std::vector<std::string> thirdColumn;
  for (const auto& l : lines) {
      std::istringstream lineIss(l);
      std::string token;
      for (int i = 0; std::getline(lineIss, token, ','); ++i) {
          if (i == 2) {  // Third column
              databaseList.push_back(token);
              break;
          }
      }
  }

  // {//============ when output is JSON  
  //   size_t pos = readBuffer.find("values");    
  //   if( pos > 0 ){
  //     std::string kaka = readBuffer.substr(pos+8);
  //     pos = kaka.find("}");
  //     kaka = kaka.substr(0, pos);
  //     int len = kaka.length();
  //     bool startFlag = false;
  //     std::string lala;
  //     char yaya = '"';
  //     for( int i = 0; i < len; i++){
  //       if( startFlag == false && kaka[i] == yaya ) {
  //         startFlag = true;
  //         lala = "";
  //         continue;
  //       }
  //       if( startFlag && kaka[i] == yaya ){
  //         startFlag = false;
  //         databaseList.push_back(lala);
  //         continue;
  //       }
  //       if( startFlag ) lala += kaka[i];
  //     }  
  //   }
  // }

  return respondStr;

}

void InfluxDB::PrintDataBaseList(){
  for( size_t i = 0; i < databaseList.size(); i++){
    printf("%2ld| %s\n", i, databaseList[i].c_str());
  }

}

std::string InfluxDB::Query(std::string databaseName, std::string influxQL_query){
  if( ! connectionOK ) return "no connection. try TestConnection() again.";
  if( influxVersion >= 2 && token.empty() ) return "token no provided, abort.";

  curl_easy_setopt(curl, CURLOPT_POST, 1);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HEADER, 0);

  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP   + "query?db=" + databaseName).c_str());

  std::string postFields = "q=" + influxQL_query;
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postFields.length()));
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postFields.c_str());

  /// The reply lands in the respondStr MEMBER, bound by Execute() -- see the note there.
  
  Execute();
  
  //printf("|%s|\n", readBuffer.c_str());
  
  return respondStr;
}

/// For a value inside a JSON string: escape '"', '\' and control characters.
static std::string JsonEscape(const std::string & s){
  std::string out;
  for( char c : s ){
    if( c == '"' || c == '\\' ){ out += '\\'; out += c; }
    else if( (unsigned char) c < 0x20 ){ char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
    else out += c;
  }
  return out;
}

void InfluxDB::PostJson(const std::string & path, const std::string & body){
  struct curl_slist * h = nullptr;
  h = curl_slist_append(h, "Content-Type: application/json");
  if( !token.empty() ) h = curl_slist_append(h, ("Authorization: Token " + token).c_str());

  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP + path).c_str());
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(curl, CURLOPT_HEADER, 0L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body.c_str());   // copied: body is gone after return
  Execute();

  /// h is freed here, so the handle must not keep pointing at it
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_slist_free_all(h);
}

bool InfluxDB::LastRequestOK(std::string & error) const{
  if( respond != CURLE_OK ){ error = "no answer from the server"; return false; }
  if( respondCode >= 200 && respondCode < 300 ) return true;
  /// one line for the log: 2.x answers with indented, multi-line JSON
  std::string body;
  for( char c : respondStr.substr(0, 300) ){
    if( c == '\n' || c == '\r' || c == '\t' ) c = ' ';
    if( c == ' ' && (body.empty() || body.back() == ' ') ) continue;
    body += c;
  }
  while( !body.empty() && body.back() == ' ' ) body.pop_back();
  error = "HTTP " + std::to_string(respondCode) + (body.empty() ? "" : ": " + body);
  return false;
}

bool InfluxDB::CreateDatabase(std::string databaseName, std::string & error){
  error.clear();
  if( ! connectionOK ){ error = "no connection"; return false; }
  if( influxVersion >= 2 && token.empty() ){ error = "a token is needed"; return false; }
  if( databaseName.empty() ){ error = "no database name"; return false; }

  if( influxVersion >= 3 ){
    PostJson("api/v3/configure/database", "{\"db\":\"" + JsonEscape(databaseName) + "\"}");
    return LastRequestOK(error);
  }

  if( influxVersion == 2 ){
    /// 2.x has no CREATE DATABASE ("not implemented", with HTTP 200). A bucket of the same name
    /// does the job: the server maps each bucket to a v1 database of that name, which is what
    /// WriteData's /write?db= uses. A bucket needs the ID of an organization; take the token's,
    /// and refuse to guess when it sees more than one.
    struct curl_slist * h = nullptr;
    h = curl_slist_append(h, ("Authorization: Token " + token).c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(curl, CURLOPT_HEADER, 0L);
    curl_easy_setopt(curl, CURLOPT_URL, (databaseIP + "api/v2/orgs").c_str());
    Execute();
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_slist_free_all(h);
    if( !LastRequestOK(error) ){ error = "cannot list the organizations, " + error; return false; }

    /// in the answer only the organizations themselves have an "id" key (the links hold URLs)
    static const std::regex idKey(R"re("id"\s*:\s*"([^"]+)")re");
    static const std::regex nameKey(R"re("name"\s*:\s*"([^"]+)")re");
    std::vector<std::string> ids, names;
    for( std::sregex_iterator it(respondStr.begin(), respondStr.end(), idKey), end; it != end; ++it ) ids.push_back((*it)[1]);
    for( std::sregex_iterator it(respondStr.begin(), respondStr.end(), nameKey), end; it != end; ++it ) names.push_back((*it)[1]);
    if( ids.empty() ){ error = "the token sees no organization"; return false; }
    if( ids.size() > 1 ){
      error = "the token sees " + std::to_string(ids.size()) + " organizations (";
      for( size_t i = 0; i < names.size(); i++ ) error += (i ? ", " : "") + names[i];
      error += "); create the bucket by hand in the right one";
      return false;
    }

    PostJson("api/v2/buckets", "{\"orgID\":\"" + JsonEscape(ids[0]) + "\",\"name\":\"" + JsonEscape(databaseName) + "\",\"retentionRules\":[]}");
    return LastRequestOK(error);
  }

  /// 1.x (or a server that did not say its version): InfluxQL through /query. The answer is
  /// HTTP 200 even when the statement fails, with the reason in an "error" field.
  char * q = curl_easy_escape(curl, ("CREATE DATABASE \"" + databaseName + "\"").c_str(), 0);
  std::string postFields = std::string("q=") + (q ? q : "");
  curl_free(q);
  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP + "query").c_str());
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HEADER, 0L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postFields.size()));
  curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, postFields.c_str());
  Execute();
  if( !LastRequestOK(error) ) return false;
  if( respondStr.find("error") != std::string::npos ){
    error = respondStr.substr(0, 300);
    return false;
  }
  return true;
}

void InfluxDB::AddDataPoint(std::string fullString){
  // printf(" InfluxDB::%s |%s| \n", __func__, fullString.c_str());
  dataPoints += fullString + "\n";
}

void InfluxDB::ClearDataPointsBuffer(){
  // printf(" InfluxDB::%s \n", __func__);
  dataPoints = "";
}

void InfluxDB::PrintDataPoints(){
  // printf(" InfluxDB::%s \n", __func__);
  printf("%s\n", dataPoints.c_str());
}

void InfluxDB::WriteData(std::string databaseName){
  /// Nothing sent -> mark it failed. Without this the early returns below leave `respond` holding
  /// whatever the PREVIOUS request set, and CheckDatabases() runs immediately before WriteData()
  /// on the GUI path (mainwindow.cpp:2842 -> :2847), so IsWriteOK() reported CURLE_OK for a write
  /// that never happened. master:5eec417 (P28).
  if( ! connectionOK || (influxVersion >= 2 && token.empty()) ){
    respond = CURLE_FAILED_INIT;
    respondCode = 0;
    return;
  }

  // printf(" InfluxDB::%s \n", __func__);
  if( dataPoints.length() == 0 ){
    respond = CURLE_FAILED_INIT;   /// same trap: an empty batch is not a successful write
    respondCode = 0;
    return;
  }
  //printf("|%s|\n", (databaseIP + "write?db=" + databaseName).c_str());
  curl_easy_setopt(curl, CURLOPT_URL, (databaseIP + "write?db=" + databaseName).c_str());
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HEADER, 0);

  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(dataPoints.length()));
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, dataPoints.c_str());
  Execute();
}

void InfluxDB::Execute(){
  // printf(" InfluxDB::%s \n", __func__);
  if( curl == nullptr ){ respond = CURLE_FAILED_INIT; return; }

  /// Bounded, because this is called from MainWindow::UpdateScalar() on the GUI THREAD, every two
  /// seconds, for the whole run. With no timeout set, curl's default is effectively forever: a
  /// database host that accepts the TCP connection and then stalls -- a wedged container, a
  /// firewall that blackholes established flows -- freezes the entire DAQ user interface, with no
  /// indication that the database is what is wrong. Losing a couple of scalar points is the right
  /// trade.
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,        3000L);
  /// Without this, libcurl's DNS resolver can take the whole process down when it times out in a
  /// thread that is not the one that armed the alarm.
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

  /// Every request -- including writes -- sends the server's reply here. Set on EACH call, not in
  /// the functions that read the reply: curl keeps options between requests on one handle, so a
  /// request that did not set it wrote the reply through a pointer to another function's already
  /// destroyed local std::string. WriteCallBack does ((std::string*)userp)->append(...), so a
  /// refused write -- exactly the case in which there IS a body -- appended to freed stack memory.
  /// master:5eec417 (P27).
  respondStr.clear();
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallBack);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &respondStr);

  try{
    respond = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &respondCode);
    //printf("==== respond %d (OK = %d)\n", respond, CURLE_OK);
    if( respond != CURLE_OK ) printf("############# InfluxDB::Execute fail | %ld\n", respondCode);
  } catch (std::exception& e){ // in case of unexpected error
    printf("%s\n", e.what());
    respond = CURLE_SEND_ERROR;
  }
}

std::string InfluxDB::QuoteField(const std::string & text){
  std::string out = "\"";
  for( char c : text ){
    if( c == '"' || c == '\\' ){ out += '\\'; out += c; }
    else if( c == '\n' || c == '\r' ) out += ' ';
    else out += c;
  }
  return out + "\"";
}

size_t InfluxDB::WriteCallBack(char *contents, size_t size, size_t nmemb, void *userp){
  // printf(" InfluxDB::%s \n", __func__);
  ((std::string*)userp)->append((char*)contents, size * nmemb);
  return size * nmemb;
}
