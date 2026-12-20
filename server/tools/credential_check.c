#include <stdio.h>
#include <sqlite3.h>
#include "teacher_api.h"
int main(int argc,char **argv) {
    if (argc!=2) { fprintf(stderr,"usage: credential-check DATABASE\n"); return 2; }
    sqlite3 *db=NULL;
    if (sqlite3_open_v2(argv[1],&db,SQLITE_OPEN_READONLY,NULL)!=SQLITE_OK) { sqlite3_close(db); return 1; }
    AppConfig cfg=config_load();
    int count=teacher_api_verify_all(&cfg,db); sqlite3_close(db);
    if (count<0) { fprintf(stderr,"credential_verification_failed\n"); return 1; }
    printf("{\"verified_credentials\":%d}\n",count); return 0;
}
