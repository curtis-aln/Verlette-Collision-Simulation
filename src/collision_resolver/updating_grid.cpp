#include "collision_resolver.h"



void CollisionResolver::add_particles_to_grid()
{
    const int n = collision_bodies_->size();
    const int frame_parity = resolution_frame_ & 1;

    spatial_grid_.clear();
    spatial_grid_.prev_cells.resize(collision_bodies_->size());
    spatial_grid_.entity_slot.assign(collision_bodies_->size(), 0);

	int i = 0;
    for (Body* body : *collision_bodies_)
    {
        const sf::Vector2f pos = body->get_pos();
        spatial_grid_.add_object(pos.x, pos.y, body->get_radius(), i++);
    }
}
