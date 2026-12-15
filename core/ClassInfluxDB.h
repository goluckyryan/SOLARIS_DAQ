#ifndef INFLUXDB_H
#define INFLUXDB_H

#include <stdio.h>
#include <iostream>
#include <vector>
#include <string>
#include <curl/curl.h>

class InfluxDB{
  private:

    CURL * curl;
    CURLcode respond;
    long respondCode;
    /// Body of the server's reply to the LAST request -- an error message, for a refused write.
    /// A MEMBER, not a local: libcurl keeps CURLOPT_WRITEDATA between requests on one handle, so
    /// three functions used to bind it to their own stack string and return. The next request that
    /// did not rebind it (WriteData) appended the reply through the dead address. master:5eec417.
    std::string respondStr;

    std::string databaseIP;
    std::string dataPoints;
    std::string token;

    struct curl_slist * headers;

    std::vector<std::string> databaseList;

    unsigned short influxVersion;
    std::string influxVersionStr;

    bool connectionOK;
    
    static size_t WriteCallBack(char *contents, size_t size, size_t nmemb, void *userp);


  

    void Execute();
  
  public:
  
    InfluxDB(std::string url, bool verbose = false);
    InfluxDB();
    ~InfluxDB();
    
    void SetURL(std::string url);
    void SetToken(std::string token);
    bool TestingConnection(bool debug = false);
    bool IsConnectionOK() const {return connectionOK;}

    unsigned short GetVersionNo() const {return influxVersion;}
    std::string GetVersionString() const {return influxVersionStr;}

    /// Query, query will be in CSV format
    std::string CheckInfluxVersion(bool debug = false);
    std::string CheckDatabases(); /// this save the list of database into databaseList
    void PrintDataBaseList();
    std::string Query(std::string databaseName, std::string query);

    /// the CheckDatabases() function must be called before  
    std::vector<std::string> GetDatabaseList() {return databaseList;}

    void CreateDatabase(std::string databaseName);
    
    /// for single or batch write, 
    /// 1, addDataPoint first, you can add as many as you like
    /// 2, writeData.
    void AddDataPoint(std::string fullString);
    unsigned int GetDataLength() const {return dataPoints.length();}
    /// Make free text safe to put inside "..." in an InfluxDB line-protocol tag value, and return
    /// it ALREADY wrapped in quotes: escapes `"` and `\`, and turns CR/LF into spaces.
    ///
    /// Why this exists: a comment containing a single `"` terminates the tag early, which breaks
    /// the line, and InfluxDB rejects a batch containing a malformed line -- so ONE operator
    /// comment loses the whole batch, including the scalar points of every channel in it. A
    /// newline does the same thing more quietly. Escaping is the only fix that keeps the text;
    /// refusing to write would lose the data too. master:9adf1c5.
    ///
    /// Caller-supplied spaces are NOT touched -- the GUI turns those into '_' itself, because
    /// Grafana renders tag values literally. Kept separate so this stays one job.
    static std::string QuoteField(const std::string & text);
    void ClearDataPointsBuffer();
    void PrintDataPoints();
    void WriteData(std::string databaseName);
    /// The request went through AND the server accepted it (2xx). CURLE_OK alone only means an
    /// HTTP exchange happened: a write refused with 400 (bad line), 401 (token) or 404 (no such
    /// database) is CURLE_OK too. master:5eec417 (P28).
    bool IsWriteOK() const {return respond == CURLE_OK && respondCode >= 200 && respondCode < 300;}
    /// HTTP status of the last request; 0 = no answer. Lets a caller say WHY, not just that it failed.
    long GetRespondCode() const {return respondCode;}
    /// The server's own words about the last request, when it sent any.
    std::string GetRespondBody() const {return respondStr;}

};

#endif
