// specific for the example
#include "Utils.h"      // Example::ToType, DegreesToRadians, TimedAlert, Dynamics vs.
#include <dis6/EntityStatePdu.h>
#include <dis6/DetonationPdu.h>
#include <dis6/utils/DataStream.h>
#include <dis6/Vector3Double.h>
#include <dis6/BurstDescriptor.h>
#include <dis6/utils/Conversion.h>

#include <QCoreApplication>
#include <QUdpSocket>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QThread>

#include <iostream>
#include <string>
#include <vector>

namespace Example
{
   enum T72_Articulation_Index
   {
      INDEX_TURRET_AZIMUTH = 0,
      INDEX_TURRET_AZIMUTH_RATE = 1,
      INDEX_GUN_ELEVATION = 2,
      INDEX_GUN_2_ELEVATION = 3
   };

   namespace Articulation
   {
      enum Motion
      {
         AZIMUTH = 11,
         AZIMUTH_RATE,
         ELEVATION
      };

      enum Part
      {
         PRIMARY_TURRET = 4096,
         PRIMARY_GUN = 4416,
         SECONDARY_GUN = 6016
      };

      enum Designator
      {
         ARTICULATED = 0,
         ATTACHED = 1
      };
   }

   enum DeadReckoningModel
   {
      STATIC = 1,
      DRM_FPW,
      DRM_RPW,
      DRM_RVW,
      DRM_FVW,
      DRM_FPB,
      DRM_RPB,
      DRM_RVB,
      DRM_FVB,
   };
}

// ---- same helper functions (unchanged DIS logic) ----

void init_entities(DIS::EntityStatePdu& friendly0,
                   DIS::EntityStatePdu& friendly1,
                   DIS::EntityStatePdu& enemy)
{
   {
      enemy.setProtocolVersion(6);
      enemy.setExerciseID(0);

      friendly0.setProtocolVersion(6);
      friendly0.setExerciseID(0);

      friendly1.setProtocolVersion(6);
      friendly1.setExerciseID(0);
   }

   {
      DIS::EntityID enemy_entity_id;
      enemy_entity_id.setSite( 0 );
      enemy_entity_id.setApplication( 1 );
      enemy_entity_id.setEntity( 1 );
      enemy.setEntityID( enemy_entity_id );

      DIS::EntityID friendly_entity_id[2];
      friendly_entity_id[0].setSite( 0 );
      friendly_entity_id[0].setApplication( 1 );
      friendly_entity_id[0].setEntity( 2 );
      friendly0.setEntityID( friendly_entity_id[0] );

      friendly_entity_id[1].setSite( 0 );
      friendly_entity_id[1].setApplication( 1 );
      friendly_entity_id[1].setEntity( 3 );
      friendly1.setEntityID( friendly_entity_id[1] );
   }

   {
      DIS::EntityType t72m;
      t72m.setCategory( 1 );
      t72m.setCountry( 222 );
      t72m.setDomain( 1 );
      t72m.setEntityKind( 1 );
      t72m.setExtra( 0 );
      t72m.setSpecific( 2 );
      t72m.setSubcategory( 2 );
      enemy.setEntityType( t72m );

      DIS::EntityType ah_1w;
      ah_1w.setCategory( 20 );
      ah_1w.setCountry( 225 );
      ah_1w.setDomain( 2 );
      ah_1w.setEntityKind( 1 );
      ah_1w.setExtra( 0 );
      ah_1w.setSpecific( 10 );
      ah_1w.setSubcategory( 2 );
      friendly0.setEntityType( ah_1w );
      friendly1.setEntityType( ah_1w );
   }

   {
      DIS::DeadReckoningParameter drp;
      drp.setDeadReckoningAlgorithm( Example::DRM_FVW );
      friendly0.setDeadReckoningParameters( drp );
      friendly1.setDeadReckoningParameters( drp );
      enemy.setDeadReckoningParameters( drp );
   }

   {
      DIS::ArticulationParameter turret_azimuth;
      turret_azimuth.setParameterType(
         DIS::Convert::MakeArticulationParameterType(
            Example::Articulation::PRIMARY_TURRET, Example::Articulation::AZIMUTH));
      turret_azimuth.setPartAttachedTo( 0 );
      turret_azimuth.setParameterTypeDesignator( Example::Articulation::ARTICULATED );

      DIS::ArticulationParameter turret_azimuth_rate;
      turret_azimuth_rate.setParameterType(
         DIS::Convert::MakeArticulationParameterType(
            Example::Articulation::PRIMARY_TURRET, Example::Articulation::AZIMUTH_RATE));
      turret_azimuth_rate.setPartAttachedTo( 0 );
      turret_azimuth_rate.setParameterTypeDesignator( Example::Articulation::ARTICULATED );

      DIS::ArticulationParameter turret_gun_elevation;
      turret_gun_elevation.setParameterType(
         DIS::Convert::MakeArticulationParameterType(
            Example::Articulation::PRIMARY_GUN, Example::Articulation::ELEVATION));
      turret_gun_elevation.setPartAttachedTo( 1 );
      turret_gun_elevation.setParameterTypeDesignator( Example::Articulation::ARTICULATED );

      DIS::ArticulationParameter gun2_elevation;
      gun2_elevation.setParameterType(
         DIS::Convert::MakeArticulationParameterType(
            Example::Articulation::SECONDARY_GUN, Example::Articulation::ELEVATION));
      gun2_elevation.setPartAttachedTo( 1 );
      gun2_elevation.setParameterTypeDesignator( Example::Articulation::ARTICULATED );

      std::vector<DIS::ArticulationParameter>& params = enemy.getArticulationParameters();
      params.clear();
      params.resize(4);
      params[Example::INDEX_TURRET_AZIMUTH]      = turret_azimuth;
      params[Example::INDEX_TURRET_AZIMUTH_RATE] = turret_azimuth_rate;
      params[Example::INDEX_GUN_ELEVATION]       = turret_gun_elevation;
      params[Example::INDEX_GUN_2_ELEVATION]     = gun2_elevation;
   }

   friendly0.setLength( friendly0.getMarshalledSize());
   friendly1.setLength( friendly1.getMarshalledSize());
   enemy.setLength(enemy.getMarshalledSize());
}

void init_effects(DIS::DetonationPdu &detonation, const DIS::EntityID& firing, const DIS::EntityID& target)
{
   {
      detonation.setProtocolVersion( 1 );
      detonation.setExerciseID( 1 );
   }

   {
      DIS::EntityID detonation_entity_id;
      detonation_entity_id.setSite( 0 );
      detonation_entity_id.setApplication( 1 );
      detonation_entity_id.setEntity( 4 );
      detonation.setMunitionID( detonation_entity_id );
   }

   {
      DIS::EventID detonation_event_id;
      detonation_event_id.setSite( 0 );
      detonation_event_id.setApplication( 1 );
      detonation_event_id.setEventNumber( 0 );
      detonation.setEventID( detonation_event_id );
   }

   {
      detonation.setFiringEntityID( firing );
      detonation.setTargetEntityID( target );
   }

   {
      DIS::Vector3Double worldPosition;
      worldPosition.setX( 50.0 );
      worldPosition.setY( 50.0 );
      worldPosition.setZ( 50.0 );
      detonation.setLocationInWorldCoordinates(worldPosition);

      DIS::BurstDescriptor burstDescriptor;
      burstDescriptor.setWarhead( 1000 );
      burstDescriptor.setFuse( 200 );
      burstDescriptor.setQuantity( 1 );
      burstDescriptor.setRate( 1 );

      detonation.setDetonationResult( 5 );
   }

   detonation.setLength( detonation.getMarshalledSize() );
}

void UpdateHelo(DIS::EntityStatePdu& helo, Example::HeloFlightDynamics& dynamics, double dt, unsigned int frame_stamp)
{
   dynamics( dt );
   helo.setEntityLocation( dynamics.position );
   helo.setEntityOrientation( dynamics.orientation );
   helo.setEntityLinearVelocity( dynamics.velocity );
   helo.setTimestamp( frame_stamp );
}

void UpdateTank(DIS::EntityStatePdu& tank, Example::TankDynamics& dynamics, double dt, unsigned int frame_stamp)
{
   dynamics.Update( dt );

   std::vector<DIS::ArticulationParameter> &params = tank.getArticulationParameters();

   DIS::ArticulationParameter& turret_azimuth = params[Example::INDEX_TURRET_AZIMUTH];
   turret_azimuth.setParameterValue( dynamics._angle_primary_turret );
   turret_azimuth.setChangeIndicator( frame_stamp );

   DIS::ArticulationParameter& turret_azimuth_rate = params[Example::INDEX_TURRET_AZIMUTH_RATE];
   turret_azimuth_rate.setChangeIndicator( 0 );
   turret_azimuth_rate.setParameterValue( dynamics._velocity_turret );

   DIS::ArticulationParameter& gun_elevation = params[Example::INDEX_GUN_ELEVATION];
   gun_elevation.setChangeIndicator( 0 );
   gun_elevation.setParameterValue( dynamics._angle_primary_gun );

   DIS::ArticulationParameter& gun2_elevation = params[Example::INDEX_GUN_2_ELEVATION];
   gun2_elevation.setChangeIndicator( frame_stamp );
   gun2_elevation.setParameterValue( dynamics._angle_secondary_gun );
}

int main(int argc, char* argv[])
{
   QCoreApplication app(argc, argv); // Qt network için güvenli başlangıç

   unsigned int port(62040);
   std::string ip("224.0.0.1");
   if( argc > 2 )
   {
      port = Example::ToType<unsigned int>( argv[1] );
      ip = argv[2];
   }

   const quint16 port16 = static_cast<quint16>(port);
   const QHostAddress destAddr(QString::fromStdString(ip));

   // --- Qt UDP socket (Connection yerine) ---
   QUdpSocket udp;

   // SDL örneğinde listen=false idi. Yine de çoğu sistemde gönderim için bind şart değil;
   // ama davranışı sabitlemek için ephemeral bind yapıyoruz.
   // (Ambiguous bind hatasına girmemek için 3 parametreli çağrı)
   if (!udp.bind(QHostAddress(QHostAddress::AnyIPv4),
                 static_cast<quint16>(0),
                 QAbstractSocket::DefaultForPlatform))
   {
      std::cerr << "bind failed: " << udp.errorString().toStdString() << std::endl;
      return 1;
   }

   DIS::DataStream buffer( DIS::BIG );

   DIS::EntityStatePdu enemy;
   DIS::EntityStatePdu friendly[2];
   init_entities( friendly[0], friendly[1], enemy );

   DIS::DetonationPdu tank_round;
   init_effects( tank_round, friendly[0].getEntityID(), enemy.getEntityID());

   // -- initialize the flight controllers -- //
   Example::Point3d IP;
   IP.x = 50.f; IP.y = 50.f; IP.z = 50.f;
   Example::HeloFlightDynamics helo_flight_dynamics_0(Example::DegreesToRadians(20.f),20., IP, 0.);
   IP.x = 75.f; IP.y = 75.f; IP.z = 75.f;
   Example::HeloFlightDynamics helo_flight_dynamics_1(Example::DegreesToRadians(40.f),40., IP, 0.);

   Example::TankDynamics tank_dynamics( Example::DegreesToRadians(10.f), Example::DegreesToRadians(20.f) );

   // --- Qt timer (Timer yerine) ---
   QElapsedTimer t;
   t.start();

   auto nowSeconds = [&]() -> double {
      return static_cast<double>(t.elapsed()) / 1000.0;
   };

   double sim_time = 0;
   double dt = 0;
   unsigned int frame_stamp = 0;

   Example::TimedAlert isDetonationReady(10.0);
   Example::TimedAlert isTimeToPrintStatistics(5.0);

   double last_time = nowSeconds();

   while (true)
   {
      const double current_time = nowSeconds();
      dt = current_time - last_time;
      sim_time += dt;
      last_time = current_time;

      UpdateHelo( friendly[0], helo_flight_dynamics_0, dt, frame_stamp );
      UpdateHelo( friendly[1], helo_flight_dynamics_1, dt, frame_stamp );
      UpdateTank( enemy, tank_dynamics, dt, frame_stamp );

      friendly[0].marshal( buffer );
      friendly[1].marshal( buffer );
      enemy.marshal( buffer );

      if (isDetonationReady(dt))
      {
         tank_round.marshal( buffer );
         std::cout << "detonation!" << std::endl;
      }

      if (isTimeToPrintStatistics(dt))
      {
         std::cout << "frame:" << frame_stamp
                   << "\t dt:" << dt
                   << std::endl;
      }

      // --- send over UDP ---
      if (!destAddr.isNull()) {
         const qint64 written = udp.writeDatagram(&buffer[0],
                                                  static_cast<qint64>(buffer.size()),
                                                  destAddr,
                                                  port16);
         if (written < 0) {
            std::cerr << "writeDatagram failed: " << udp.errorString().toStdString() << std::endl;
         }
      } else {
         std::cerr << "Invalid destination address: " << ip << std::endl;
      }

      buffer.clear();
      frame_stamp++;

      // Example::sleep(10000) yerine:
      QThread::msleep(10000);
   }

   return 0;
}
