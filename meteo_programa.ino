/*
Estaçao meteo com ESP32

Funçoes:
-Conta basculas do pluviometro
-Mede velocidade e direçao do vento (simulçao por enquanto)
-Transmite medidas no formato JSON em MQTT a cada intervalo
-Deep sleep (sono profundo) entre duas transmissoes para economizar bateria. Acorda por temporizador ou basculas do pluviometro.

Formato mensagem, JSON: {"chuva":0.40, "vento":"25.9", "dir":90}
*/
#include <WiFi.h>
#include <PubSubClient.h>
#include "driver/rtc_io.h" //para poder ajustar pin pluvio durante sleep

#define ANTIREBOUNCE 150 //tempo (em ms) durante o qual as bordas sao ignoradas
#define MM_PAR_BASCULE 0.2 //mm de chuva por bascula

//////////Variavéis globais////////

// wifi id e broker
const char* ssid = "VIVOFIBRA-9C71";
const char* password = "TvGkuuiHmJ";
const char* mqtt_server = "192.168.15.6";
const int mqtt_port = 1883;
const char* topic_data = "stationMeteo";

const uint64_t intervalo = 20; // transmite a cada 20 segundos (test)
//const uint64_t intervalo = 15*60; // transmite a cada 15 minutos (realidade)
const unsigned long TIMEOUT_WIFI_MS = 10000;//desiste de conectar ao wifi apos 10s
const bool SIMULATION = true;//false quando anonenometro e detetor de potencia conectados

// PIN dos sensores
const int PIN_PLUVIOMETRO = 4;
const gpio_num_t PIN_PLUVIO_RTC = GPIO_NUM_4; //pin4 no formato das funçoes RTC
const int PIN_ANENOMETRO = 26;
const int PIN_GIROUETTE = 34;

//memoria RTC (ela nao é apagada durante deep sleep)
RTC_DATA_ATTR volatile unsigned long basculas = 0;//basculas que ainda nao foram transmitidas
RTC_DATA_ATTR int numWakeup = 0; // numero de vezes que o esp32 acordou
RTC_DATA_ATTR time_t nextTransmision = 0; // horario da proxima transmissao 

//volatile: a variavel pode ser modificade pela interupçao a qualquer momento
volatile unsigned long lastTime = 0; //hora da ultima bascula contada (anti rebounce)

//instanciaçao cliente mqtt sobre uma conexao tcp wifi
WiFiClient espClient;
PubSubClient client(espClient);

///////////Sensoress//////////

//funçao IRAM_ATTR é guardada na RAM interna rapida
//a rotina de interrupçao. Ela é chamada automaticamente a cada bascula, ou seja, cada borda de descida no pin
void IRAM_ATTR isrPluvio() {
  unsigned long now = millis();
  if (now - lastTime > ANTIREBOUNCE) { // ignora o bounce do contato
    basculas++;
    lastTime = now;
  }
}

//espera o contato do pluviometre abrir de novo antes de voltar a dormir
//o limite é de 2 segundos para nao ficar bloqueado se o contato ficar fechado
void waitEndBascula(){
  unsigned long start = millis();
  while(digitalRead(PIN_PLUVIOMETRO) == LOW && millis() - start < 2000){
    delay(10);
  }
  delay(ANTIREBOUNCE);
}

//anenometro: velocidade do vento em km/h
float velocidadeVento() {
  if (SIMULATION) {
    return random(0, 400) / 10.0;//valor aleatorio entre 0 e 40           
  }
  return 0;
}

//sensor de direçao do vento 
int direcaoVento() {
  if (SIMULATION) {
    return random(0, 3600) / 10.0;//valor de angulo
  }
  return 0;
}

/////////Rede///////

// return true se conectado e false se falha depois de TIMEOUT_WIFI_MS
bool connectarWiFi() {
  Serial.print("Conexao WiFi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if(millis() - start > TIMEOUT_WIFI_MS){
      Serial.println("Error (timeout)");
      return false;
    }
    delay(200);
  }
  Serial.print("\nWiFi connectado com IP: ");
  Serial.println(WiFi.localIP());
  return true;
}

//3 tentativas antes de abandonar a conexao ao broker
bool connectarMQTT(){
  client.setServer(mqtt_server, mqtt_port);
  int tentativa = 0;
  for(tentativa = 1; tentativa <= 3; tentativa ++){
    Serial.print("Conexao MQTT, tentativa numero ");
    Serial.print(tentativa);
    Serial.print("...");
    if (client.connect("ESP32_Station_Meteo")) {
    Serial.println(" Ok");
    return true;
  }
  Serial.print(" Error code = ");
  Serial.println(client.state());//se -2 = broker inacessivel
  delay(500);
  }
  return false;
}

//modo sleep ebtre 2 comunicaçoes: desligar wifi e MQTT para economizar energia
void desconectar() {
  client.disconnect();
  delay(100);
  WiFi.disconnect(true);
  Serial.println("WiFi desconectado");
}

// ciclo completo: medir --> se conectar --> tranmsitir --> desligar wifi e mqtt

void medirEMandar() {
  Serial.println("Ciclo de medida: ");

  //medida
  noInterrupts();//uso de bloqueio de interupçoes durant µs para que nenhuma interupçao possa modificar basculas no meio da leitura
  unsigned long tosend = basculas;//copia o contador sem esvaziar
  interrupts();
  float chuva = tosend * MM_PAR_BASCULE;
  float vento = velocidadeVento();
  int direcao = direcaoVento();

  //se conectar e transmitir
  bool sent = false;
  if(connectarWiFi() && connectarMQTT()){
    char payload[100];
    snprintf(payload, sizeof(payload), "{\"chuva\":%.2f,\"vento\":%.1f,\"dir\":%d}", chuva, vento, direcao);

    if(client.publish(topic_data, payload)){
      Serial.print("Mandar: ");
      Serial.println(payload);
      sent = true;
    } 
    else {
      Serial.println("Error MQTT");
    }
    client.loop();
    delay(100);
  }

  //tira do contador o que foi realmente transmitido
  if(sent) {
    noInterrupts();
    basculas -= tosend; //basculas recebidas durante transmissao sao salvadas
    interrupts();
  }
  else {
    Serial.println("Error transmissao. O valor de chuva sera mandado na proxima tranmissao");
  }

  //desligar tudo
  desconectar();
}

//deep sleep
void dormir(){
  //fica dormindo no tempo que sobra ate a proxima transmissao
  //o time() continua durante o deep sleep para que o despertar pelo pluviometro nao atrase a proxima transmissao
  long resto = nextTransmision - time(nullptr);
  if(resto<1) resto = 1;

  Serial.print("ESP32 vai dormir durante ");
  Serial.print(resto);
  Serial.print("s ");
  Serial.print(basculas);
  Serial.println("\n");
  Serial.flush();

  //motivo para acordar: temporizador para transmissao
  esp_sleep_enable_timer_wakeup((uint64_t)resto * 1000000ULL);

  //motivo para acordar: bascula do pluviometro (acorda quando o pin 4 passa a low)
  esp_sleep_enable_ext0_wakeup(PIN_PLUVIO_RTC, 0);
  rtc_gpio_pullup_en(PIN_PLUVIO_RTC); //o intput_pullup normal é desligado do sleep, so o pull up rtc fica acordado
  rtc_gpio_pulldown_dis(PIN_PLUVIO_RTC);

  esp_deep_sleep_start(); //o esp32 dorme e quando acorda executa a funçao setup()
}

///////Programa principal///////
void setup() {
  Serial.begin(115200);
  delay(200);

  //pin 4 volta a ser usado normalmente apos o ESP32 acordar
  rtc_gpio_deinit(PIN_PLUVIO_RTC);
  pinMode(PIN_PLUVIOMETRO, INPUT_PULLUP);
  pinMode(PIN_ANENOMETRO, INPUT_PULLUP);

  //estado do pluviometro apos ESP32 acordar
  Serial.print("Estado do pin do pluviometro: ");
  Serial.println(digitalRead(PIN_PLUVIOMETRO) == HIGH ? "HIGH (contato aberto)" : "LOW (contato fechado)");

  numWakeup++;

  //motivo pelo qual o ESP32 acordou
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

  if(cause == ESP_SLEEP_WAKEUP_EXT0){//acordado pelo pluviometro
    basculas++;

    Serial.print("\nQuantidade de vezes que o ESP32 acordou: ");
    Serial.print(numWakeup);
    Serial.print("\nBasculas na fila de espera: ");
    Serial.print(basculas);
    Serial.print("\n");

    waitEndBascula();

    if(time(nullptr) < nextTransmision){
      dormir();// se nao é horario de transmissao, voltar a dormir
    }
    //senao, é a hora e continua para transmissao
  }
    
  else if(cause == ESP_SLEEP_WAKEUP_TIMER){
    //acordado pelo temporizador
    Serial.print("\nQuantidade de vezes que o ESP32 acordou:  ");
    Serial.print(numWakeup);
    Serial.println("\nTemporizador --> transmissao");
  }

  else {
    //primeira inicializaçao(RTC apagada)
    Serial.println("Start estaçao Meteo");
    basculas = 0;
    numWakeup = 1;
    nextTransmision = time(nullptr);//transmitir imediatamente
  }

  //durante transmissao, as basculas sao contadas por interrupçao
  attachInterrupt(digitalPinToInterrupt(PIN_PLUVIOMETRO), isrPluvio, FALLING);// appel fonction quand broche passe de high a low
  medirEMandar();

  detachInterrupt(digitalPinToInterrupt(PIN_PLUVIOMETRO));

  //marcar proxima transmissao
  nextTransmision += intervalo;
  if(nextTransmision <= time(nullptr)){
    nextTransmision = time(nullptr) + intervalo; //caso tenha atraso
  }

  dormir();

}


void loop() {
//nao tem porque o ESP32 executa setup() e depois dorme
}