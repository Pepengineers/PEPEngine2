#pragma once
#include "Engine.Core/ECS/Entity.h"

struct ParentComponent
{
    explicit ParentComponent(Entity parent, size_t siblingOrder = InvalidIndex) : Parent(parent), SiblingOrder(siblingOrder) {}
    Entity Parent;
    size_t SiblingOrder;
};
